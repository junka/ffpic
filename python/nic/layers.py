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
