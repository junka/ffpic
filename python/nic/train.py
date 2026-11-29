"""Train the stage 0 model for one rate point.

  L = lambda * 255^2 * MSE + bpp

MSE lambdas used for the RD curve (as in CompressAI, so numbers compare):
0.0018 0.0035 0.0067 0.0130 0.0250 0.0483
"""

from __future__ import annotations

import argparse
import math
import os
import time

import torch
import torch.nn.functional as F
from torch.utils.data import DataLoader

from .data import FullImageDataset, PatchDataset
from .model import ARCH_GROUPED, ARCH_NAMES, build_model, load_checkpoint, pad_to_align, save_checkpoint


def pick_device(name):
    if name != "auto":
        return torch.device(name)
    if torch.cuda.is_available():
        return torch.device("cuda")
    if torch.backends.mps.is_available():
        return torch.device("mps")
    return torch.device("cpu")


def bits(likelihoods):
    return sum(-torch.log2(l).sum() for l in likelihoods.values())


@torch.no_grad()
def evaluate(model, loader, device):
    """Mean estimated bpp and RGB PSNR over whole pictures (no actual coding)."""
    model.eval()
    tot_bpp = tot_psnr = 0.0
    for x in loader:
        x = x.to(device)
        h, w = x.shape[-2:]
        out = model(pad_to_align(x))
        x_hat = out["x_hat"][..., :h, :w].clamp(0, 1)
        tot_bpp += float(bits(out["likelihoods"])) / (h * w)
        mse = float(F.mse_loss(torch.round(x_hat * 255), torch.round(x * 255)))
        tot_psnr += 10 * math.log10(255 ** 2 / max(mse, 1e-10))
    model.train()
    return tot_bpp / len(loader), tot_psnr / len(loader)


def forever(loader):
    while True:
        for batch in loader:
            yield batch


def main():
    ap = argparse.ArgumentParser(description="train a NIC rate point")
    ap.add_argument("--train-dir", required=True)
    ap.add_argument("--val-dir", help="whole pictures, e.g. Kodak")
    ap.add_argument("--out", default="runs/nic")
    ap.add_argument("--lambda", dest="lmbda", type=float, default=0.0130)
    ap.add_argument("--arch", choices=sorted(ARCH_NAMES), default="grouped",
                    help="hyperprior: stage 0 baseline; grouped: ResNet + Swin transforms "
                         "with the grouped checkerboard (MTP style) entropy model")
    ap.add_argument("--N", type=int, default=128)
    ap.add_argument("--M", type=int, default=192)
    ap.add_argument("--groups", type=int, nargs="+", help="grouped: channel groups summing to M")
    ap.add_argument("--heads", type=int, default=8, help="grouped: attention heads")
    ap.add_argument("--window", type=int, default=8, help="grouped: attention window")
    ap.add_argument("--patch", type=int, default=256)
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--steps", type=int, default=2_000_000)
    ap.add_argument("--lr", type=float, default=1e-4)
    ap.add_argument("--lr-drop", type=float, default=0.9, help="fraction of steps where lr drops 10x")
    ap.add_argument("--aux-lr", type=float, default=1e-3)
    ap.add_argument("--clip", type=float, default=1.0)
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--device", default="auto")
    ap.add_argument("--log-every", type=int, default=100)
    ap.add_argument("--val-every", type=int, default=5000)
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--resume")
    args = ap.parse_args()

    torch.manual_seed(args.seed)
    device = pick_device(args.device)
    os.makedirs(args.out, exist_ok=True)

    step, best = 0, float("inf")
    if args.resume:
        model, ckpt = load_checkpoint(args.resume)
        step, best = ckpt.get("step", 0), ckpt.get("best", best)
    else:
        arch = ARCH_NAMES[args.arch]
        config = {"N": args.N, "M": args.M}
        if arch == ARCH_GROUPED:
            config.update(groups=args.groups, heads=args.heads, window=args.window)
        model, ckpt = build_model(arch, **config), None
    model.to(device).train()
    print("arch %d %s, %.2fM parameters" % (model.arch_id, model.config(),
          sum(p.numel() for p in model.parameters()) / 1e6), flush=True)

    opt = torch.optim.Adam(model.main_parameters(), lr=args.lr)
    aux_opt = torch.optim.Adam(model.aux_parameters(), lr=args.aux_lr)
    if ckpt and "opt" in ckpt:
        opt.load_state_dict(ckpt["opt"])
        aux_opt.load_state_dict(ckpt["aux_opt"])

    loader = DataLoader(PatchDataset(args.train_dir, args.patch), batch_size=args.batch,
                        shuffle=True, drop_last=True, num_workers=args.workers,
                        persistent_workers=args.workers > 0,
                        pin_memory=device.type == "cuda")
    val = None
    if args.val_dir:
        val = DataLoader(FullImageDataset(args.val_dir), batch_size=1, num_workers=0)

    drop_at = int(args.steps * args.lr_drop)
    batches = forever(loader)
    t0 = time.time()
    while step < args.steps:
        lr = args.lr * (0.1 if step >= drop_at else 1.0)
        for g in opt.param_groups:
            g["lr"] = lr

        x = next(batches).to(device, non_blocking=True)
        out = model(x)
        bpp = bits(out["likelihoods"]) / (x.size(0) * x.size(2) * x.size(3))
        mse = F.mse_loss(out["x_hat"], x)
        loss = args.lmbda * 255 ** 2 * mse + bpp

        opt.zero_grad(set_to_none=True)
        loss.backward()
        if args.clip > 0:
            torch.nn.utils.clip_grad_norm_(model.main_parameters(), args.clip)
        opt.step()

        aux = model.entropy_bottleneck.aux_loss()
        aux_opt.zero_grad(set_to_none=True)
        aux.backward()
        aux_opt.step()
        step += 1

        if step % args.log_every == 0:
            psnr = 10 * math.log10(1 / max(mse.item(), 1e-10))
            print("step %d loss %.4f bpp %.4f psnr %.2f aux %.1f lr %.0e %.1f it/s" % (
                step, loss.item(), bpp.item(), psnr, aux.item(), lr,
                args.log_every / (time.time() - t0)), flush=True)
            t0 = time.time()

        if step % args.val_every == 0 or step == args.steps:
            extra = {"step": step, "lambda": args.lmbda, "opt": opt.state_dict(),
                     "aux_opt": aux_opt.state_dict(), "best": best}
            if val is not None:
                v_bpp, v_psnr = evaluate(model, val, device)
                v_loss = args.lmbda * 255 ** 2 * 10 ** (-v_psnr / 10) + v_bpp
                print("val step %d bpp %.4f psnr %.2f" % (step, v_bpp, v_psnr), flush=True)
                if v_loss < best:
                    best = extra["best"] = v_loss
                    save_checkpoint(os.path.join(args.out, "best.pth"), model, **extra)
            save_checkpoint(os.path.join(args.out, "last.pth"), model, **extra)
            t0 = time.time()


if __name__ == "__main__":
    main()
