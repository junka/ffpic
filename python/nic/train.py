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
from .metrics import ms_ssim, ms_ssim_loss, ssim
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
    """Mean bpp, RGB PSNR, SSIM and MS-SSIM over whole pictures (no coding).

    SSIM and MS-SSIM use rgb-baseline units: 8-bit samples, 11 x 11 Gaussian
    window, sigma 1.5; MS-SSIM over the 5 standard scales.
    """
    model.eval()
    tot_bpp = tot_psnr = tot_ssim = tot_ms = 0.0
    for x in loader:
        x = x.to(device)
        h, w = x.shape[-2:]
        out = model(pad_to_align(x))
        x_hat = out["x_hat"][..., :h, :w].clamp(0, 1)
        tot_bpp += float(bits(out["likelihoods"])) / (h * w)
        x8 = torch.round(x * 255)
        x_hat8 = torch.round(x_hat * 255)
        mse = float(F.mse_loss(x_hat8, x8))
        tot_psnr += 10 * math.log10(255 ** 2 / max(mse, 1e-10))
        tot_ssim += float(ssim(x_hat8, x8).mean())
        tot_ms += float(ms_ssim(x_hat8, x8).mean())
    model.train()
    n = len(loader)
    return tot_bpp / n, tot_psnr / n, tot_ssim / n, tot_ms / n


def forever(loader):
    while True:
        for batch in loader:
            yield batch


def main():
    ap = argparse.ArgumentParser(description="train a NIC rate point")
    ap.add_argument("--train-dir", required=True)
    ap.add_argument("--val-dir", help="whole pictures, e.g. Kodak")
    ap.add_argument("--out", default="runs/nic")
    ap.add_argument("--lambda", dest="lmbda", type=float, default=0.0130,
                    help="weight of 255^2 * MSE; a rate point is (lambda, lambda-ssim)")
    ap.add_argument("--lambda-ssim", type=float, default=0.0,
                    help="weight of 1 - MS-SSIM (0: MSE-only loss, the standard "
                         "RD baseline; >0 trades PSNR for SSIM/MS-SSIM)")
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
    ap.add_argument("--amp", choices=("off", "bf16", "fp16"), default="off",
                    help="autocast the training forward/backward only.  Validation "
                         "and coding stay fp32: the entropy model's float mean and "
                         "scale pick the CDF table, so bf16 there changes the "
                         "bitstream.  bf16 needs no GradScaler; fp16 does.")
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

    # Autocast the training step only.  bf16 has the range of fp32, so no
    # scaler; fp16 underflows and needs one.
    amp_dtype = {"off": None, "bf16": torch.bfloat16, "fp16": torch.float16}[args.amp]
    use_amp = amp_dtype is not None and device.type == "cuda"
    scaler = torch.amp.GradScaler("cuda", enabled=use_amp and amp_dtype == torch.float16)
    if args.amp != "off" and not use_amp:
        print("--amp %s ignored: autocast needs a cuda device" % args.amp, flush=True)
    elif use_amp:
        print("training autocast: %s" % args.amp, flush=True)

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
        with torch.autocast(device.type, dtype=amp_dtype, enabled=use_amp):
            out = model(x)
        # The loss terms stay fp32 even under autocast: bpp sums log2 of
        # likelihoods down to 1e-9, and the SSIM loss has a fractional power
        # near zero, both of which bf16 rounds away.
        x_hat = out["x_hat"].float()
        likelihoods = {k: v.float() for k, v in out["likelihoods"].items()}
        bpp = bits(likelihoods) / (x.size(0) * x.size(2) * x.size(3))
        mse = F.mse_loss(x_hat, x)
        loss = args.lmbda * 255 ** 2 * mse + bpp
        d = None
        if args.lambda_ssim > 0:
            # No rounding on this path: the gradient must survive.  The
            # metric scales with data_range, so convert both sides to the
            # 8-bit scale the validation number uses; that keeps the logged
            # dssim comparable to (1 - val ms-ssim).
            d = ms_ssim_loss(x_hat * 255, x * 255, data_range=255.0).mean()
            loss = loss + args.lambda_ssim * d

        opt.zero_grad(set_to_none=True)
        scaler.scale(loss).backward()
        if args.clip > 0:
            scaler.unscale_(opt)
            torch.nn.utils.clip_grad_norm_(model.main_parameters(), args.clip)
        scaler.step(opt)
        scaler.update()

        aux = model.entropy_bottleneck.aux_loss()
        aux_opt.zero_grad(set_to_none=True)
        aux.backward()
        aux_opt.step()
        step += 1

        if step % args.log_every == 0:
            psnr = 10 * math.log10(1 / max(mse.item(), 1e-10))
            extra = ""
            if args.lambda_ssim > 0:
                extra = " dssim %.4f " % d.item()
            print("step %d loss %.4f bpp %.4f psnr %.2f aux %.1f lr %.0e %s%.1f it/s" % (
                step, loss.item(), bpp.item(), psnr, aux.item(), lr, extra,
                args.log_every / (time.time() - t0)), flush=True)
            t0 = time.time()

        if step % args.val_every == 0 or step == args.steps:
            extra = {"step": step, "lambda": args.lmbda,
                     "lambda_ssim": args.lambda_ssim, "amp": args.amp,
                     "opt": opt.state_dict(),
                     "aux_opt": aux_opt.state_dict(), "best": best}
            if val is not None:
                v_bpp, v_psnr, v_ssim, v_ms = evaluate(model, val, device)
                v_loss = args.lmbda * 255 ** 2 * 10 ** (-v_psnr / 10) + v_bpp
                if args.lambda_ssim > 0:
                    v_loss = v_loss + args.lambda_ssim * (1 - v_ms)
                print("val step %d bpp %.4f psnr %.2f ssim %.4f ms-ssim %.4f val-loss %.4f" % (
                    step, v_bpp, v_psnr, v_ssim, v_ms, v_loss), flush=True)
                if v_loss < best:
                    best = extra["best"] = v_loss
                    save_checkpoint(os.path.join(args.out, "best.pth"), model, **extra)
            save_checkpoint(os.path.join(args.out, "last.pth"), model, **extra)
            t0 = time.time()


if __name__ == "__main__":
    main()
