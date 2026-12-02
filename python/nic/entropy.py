"""Entropy models and their integer CDF tables.

Every CDF table has PRECISION bits of total frequency and n + 1 symbols: n
in-range values plus a trailing escape symbol for values outside the table
(see nic.rans for how an escaped value is coded).  Tables are computed once in
float64 by the exporter and shipped to C as integers; C never recomputes them.
"""

from __future__ import annotations

import math

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

from .layers import lower_bound
from .rans import PRECISION, TOTAL
LIKELIHOOD_MIN = 1e-9
# Relative dead band around every scale-table boundary: a prediction must beat
# the boundary by this much to move up a table, so float noise cannot change
# the choice.  1e-4 is far above the ~4e-7 spread seen between C and PyTorch
# and far below the ~1.14x spacing of adjacent table entries.
SCALE_EPS = 1e-3


def ste_round(x):
    return x + (torch.round(x) - x).detach()


def uniform_noise(x):
    return x + torch.empty_like(x).uniform_(-0.5, 0.5)


def pmf_to_cdf(pmf, tail):
    """Quantise a pmf (plus escape mass) to an integer CDF summing to TOTAL.

    Every symbol, the escape included, gets a frequency of at least 1.  The
    rounding residual is settled on the most probable symbols, deterministically.
    Returns a list of n + 2 cumulative frequencies, first 0, last TOTAL.
    """
    p = np.append(np.asarray(pmf, dtype=np.float64), max(float(tail), 0.0))
    p = np.maximum(p, 0.0)
    if len(p) > TOTAL:
        raise ValueError("table of %d symbols does not fit %d bits" % (len(p), PRECISION))
    p /= p.sum()
    freq = np.maximum(1, np.floor(p * TOTAL)).astype(np.int64)
    diff = TOTAL - int(freq.sum())
    order = np.argsort(-freq, kind="stable")
    if diff > 0:
        freq[order[0]] += diff
    i = 0
    while diff < 0:
        j = order[i]
        take = min(-diff, int(freq[j]) - 1)
        freq[j] -= take
        diff += take
        i += 1
    cdf = np.zeros(len(freq) + 1, dtype=np.int64)
    np.cumsum(freq, out=cdf[1:])
    assert cdf[-1] == TOTAL
    return cdf.tolist()


class EntropyBottleneck(nn.Module):
    """Non-parametric factorised density, one per channel (Balle et al. 2018).

    Coding uses symbols s = round(z - median); the table of channel c covers
    s in [offset_c, offset_c + n_c).  `quantiles` (lower tail, median, upper
    tail) are trained by aux_loss() only.
    """

    def __init__(self, ch, init_scale=10.0, filters=(3, 3, 3, 3), tail_mass=1e-9):
        super().__init__()
        self.ch = ch
        self.tail_mass = tail_mass
        dims = (1,) + tuple(filters) + (1,)
        scale = init_scale ** (1.0 / (len(dims) - 1))
        self.matrices = nn.ParameterList()
        self.biases = nn.ParameterList()
        self.factors = nn.ParameterList()
        for i in range(len(dims) - 1):
            init = math.log(math.expm1(1.0 / scale / dims[i + 1]))
            self.matrices.append(nn.Parameter(torch.full((ch, dims[i + 1], dims[i]), init)))
            self.biases.append(nn.Parameter(torch.empty(ch, dims[i + 1], 1).uniform_(-0.5, 0.5)))
            if i < len(dims) - 2:
                self.factors.append(nn.Parameter(torch.zeros(ch, dims[i + 1], 1)))
        q = torch.tensor([-init_scale, 0.0, init_scale]).repeat(ch, 1, 1)
        self.quantiles = nn.Parameter(q)
        t = math.log(2.0 / tail_mass - 1.0)
        self.register_buffer("target", torch.tensor([-t, 0.0, t]))

    def _logits_cumulative(self, x, stop_gradient):
        """Logit of the CDF; x has shape (C, 1, K)."""
        logits = x
        for i, m in enumerate(self.matrices):
            m = F.softplus(m.to(x.dtype))
            b = self.biases[i].to(x.dtype)
            if stop_gradient:
                m, b = m.detach(), b.detach()
            logits = torch.matmul(m, logits) + b
            if i < len(self.factors):
                f = torch.tanh(self.factors[i].to(x.dtype))
                if stop_gradient:
                    f = f.detach()
                logits = logits + f * torch.tanh(logits)
        return logits

    def aux_loss(self):
        logits = self._logits_cumulative(self.quantiles, stop_gradient=True)
        return (logits - self.target).abs().sum()

    def medians(self):
        return self.quantiles[:, 0, 1].detach()

    def _likelihood(self, z):
        b, c, h, w = z.shape
        v = z.permute(1, 0, 2, 3).reshape(c, 1, -1)
        lower = self._logits_cumulative(v - 0.5, stop_gradient=False)
        upper = self._logits_cumulative(v + 0.5, stop_gradient=False)
        sign = -torch.sign(lower + upper).detach()
        lik = (torch.sigmoid(sign * upper) - torch.sigmoid(sign * lower)).abs()
        return lik.reshape(c, b, h, w).permute(1, 0, 2, 3)

    def forward(self, z):
        med = self.medians().view(1, -1, 1, 1)
        if self.training:
            lik = self._likelihood(uniform_noise(z))
            z_hat = ste_round(z - med) + med
        else:
            z_hat = torch.round(z - med) + med
            lik = self._likelihood(z_hat)
        return z_hat, lower_bound(lik, LIKELIHOOD_MIN)

    @torch.no_grad()
    def build_tables(self):
        """Returns (medians f32[C], offsets i32[C], list of C CDFs)."""
        if self.quantiles.device.type != "cpu":
            raise ValueError("build tables on a CPU copy of the model (float64)")
        q = self.quantiles.detach().double()
        med = q[:, 0, 1]
        minima = torch.clamp(torch.ceil(med - q[:, 0, 0]), min=0).long()
        maxima = torch.clamp(torch.ceil(q[:, 0, 2] - med), min=0).long()
        k = int((minima + maxima).max()) + 1
        samples = med[:, None] - minima[:, None].double() + torch.arange(k, dtype=torch.float64)
        samples = samples[:, None, :]
        lower = self._logits_cumulative(samples - 0.5, stop_gradient=True)[:, 0, :]
        upper = self._logits_cumulative(samples + 0.5, stop_gradient=True)[:, 0, :]
        sign = -torch.sign(lower + upper)
        pmf = (torch.sigmoid(sign * upper) - torch.sigmoid(sign * lower)).abs()
        cdfs = []
        for c in range(self.ch):
            n = int(minima[c] + maxima[c]) + 1
            tail = float(torch.sigmoid(lower[c, 0]) + torch.sigmoid(-upper[c, n - 1]))
            cdfs.append(pmf_to_cdf(pmf[c, :n].numpy(), tail))
        medians = self.quantiles.detach()[:, 0, 1].float().cpu().numpy()
        return medians, (-minima).int().numpy(), cdfs


def default_scale_table(lo=0.11, hi=256.0, n=64):
    return torch.exp(torch.linspace(math.log(lo), math.log(hi), n))


def _std_cdf(x):
    return 0.5 * torch.erfc(-x * (2 ** -0.5))


class GaussianConditional(nn.Module):
    """Gaussian with predicted mean and scale.

    Coding uses q = round(y - mean) with the CDF of the smallest table scale
    that is >= the predicted scale (scale_index()).
    """

    def __init__(self, scale_bound=0.11, tail_mass=1e-9):
        super().__init__()
        self.scale_bound = scale_bound
        self.tail_mass = tail_mass
        self.register_buffer("scale_table", default_scale_table(lo=scale_bound))

    def _likelihood(self, y, mean, scale):
        scale = lower_bound(scale, self.scale_bound)
        v = (y - mean).abs()
        return _std_cdf((0.5 - v) / scale) - _std_cdf((-0.5 - v) / scale)

    def forward(self, y, mean, scale):
        if self.training:
            lik = self._likelihood(uniform_noise(y), mean, scale)
            y_hat = ste_round(y - mean) + mean
        else:
            y_hat = torch.round(y - mean) + mean
            lik = self._likelihood(y_hat, mean, scale)
        return y_hat, lower_bound(lik, LIKELIHOOD_MIN)

    def scale_index(self, scale):
        """Smallest table whose scale the prediction does not exceed by more
        than a relative dead band.

        A plain `scale > table[k]` is undecidable when the prediction lands on
        a boundary: two float implementations that differ in the last bits
        pick different tables and the rANS streams diverge (measured on a real
        model: four symbols within 4e-7 of a boundary).  Requiring the
        prediction to beat the boundary by SCALE_EPS puts a neighbourhood of
        every boundary on the lower table, so the choice is stable under that
        noise.  coding/nic_grouped.c uses the same rule.
        """
        idx = torch.zeros_like(scale, dtype=torch.long)
        for s in self.scale_table[:-1]:
            idx += (scale.double() > s.double() * (1.0 + SCALE_EPS)).long()
        return idx

    @torch.no_grad()
    def build_tables(self):
        """Returns (scale_table f32[S], offsets i32[S], list of S CDFs)."""
        z = float(torch.special.ndtri(torch.tensor(1.0 - self.tail_mass / 2, dtype=torch.float64)))
        offsets, cdfs = [], []
        for s in self.scale_table.double().cpu():
            s = float(s)
            k = int(math.ceil(s * z))
            sym = torch.arange(-k, k + 1, dtype=torch.float64)
            pmf = _std_cdf((sym + 0.5) / s) - _std_cdf((sym - 0.5) / s)
            tail = 2.0 * float(_std_cdf(torch.tensor((-k - 0.5) / s, dtype=torch.float64)))
            offsets.append(-k)
            cdfs.append(pmf_to_cdf(pmf.numpy(), tail))
        return self.scale_table.float().cpu().numpy(), np.array(offsets, dtype=np.int32), cdfs
