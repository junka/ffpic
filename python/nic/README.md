# NIC — neural image codec, training side

PyTorch training and the reference coder for ffpic's learned image codec.
No CompressAI: the entropy models, CDF quantisation and rANS coder are written
here so the C decoder can match them bit for bit.

Two architectures, see `model.py` and "Architectures" below: arch 1 is the
stage 0 mean-scale hyperprior, arch 2 adds ResNet + Swin transforms and a
grouped checkerboard ("MTP style") entropy model.  The C decoder in
`coding/nic.c` reads arch 1 and arch 2.  Arch 2 streams decoded with float
scales are not portable (PyTorch and C round differently, enough to pick a
different CDF table on a real picture); the fix is the integer scale path
(`intops.py`, `intmodel.py`, `intscale.py`, `coding/nic_int.c`), which runs
h_s, cc, sc and the heads as int8 convolutions so both sides choose the same
table.  Use `Codec(model, scale_net=IntScaleModel(model).calibrate(pics))` and
export with `export_bytes(...) + export_scale_net_bytes(...)`.

`DESIGN.md` records the published work each piece follows, the module
structure, and the interfaces to satisfy to replace a transform, an entropy
model or a whole architecture without breaking the bitstream or the C side.

## Trained weights

The checkpoints and the int8 decoder `.bin` live in
[`junkaX/ffpic-nic`](https://www.modelscope.cn/models/junkaX/ffpic-nic)
([中文说明](https://www.modelscope.cn/models/junkaX/ffpic-nic/file/view/master/README_zh.md)):

| file | what |
|:--|:--|
| `arch2_grouped/grouped_n128_m192_lambda0.013.pth` | arch 2, 10.2M params, 0.4854 bpp / 33.17 dB / 0.9006 SSIM on Kodak |
| `arch1_hyper/hyper_n128_m192_lambda0.013.pth` | arch 1, 6.8M params, 0.5147 bpp / 32.62 dB / 0.8962 SSIM |
| `exported/arch2_grouped_decoder_int8.bin` | the `.bin` the C decoder loads (int8 weights + integer scale path) |
| `exported/sample_kodim01.nic` | a stream coded with that `.bin`, for a smoke test |
| `export_decoder.py` | rebuilds a `.bin` from a checkpoint |

```bash
modelscope download junkaX/ffpic-nic --local_dir nic-weights               # 213 MB
modelscope download junkaX/ffpic-nic --local_dir nic-weights --include "exported/*"

# decode the sample with the C decoder (from the build directory)
NIC_MODEL=nic-weights/exported/arch2_grouped_decoder_int8.bin \
  ./picinfo nic-weights/exported/sample_kodim01.nic

# or with this reference coder
python3 -m nic.codec decode nic-weights/arch2_grouped/grouped_n128_m192_lambda0.013.pth \
  nic-weights/exported/sample_kodim01.nic kodim01_dec.png
```

The `.bin` and the sample stream share model id `a095ef6d3fb392dc`; a stream and the model it
was coded with must travel together.

## Files

| File | What it does |
|:-----|:-------------|
| `layers.py`   | simplified GDN / IGDN, sub-pixel conv, residual bottleneck, Swin window attention block, gradient-preserving lower bound |
| `entropy.py`  | factorised entropy bottleneck for z, Gaussian conditional for y, integer CDF tables |
| `rans.py`     | reference rANS (32-bit state, 16-bit frequencies, escape + 4-bit bypass) |
| `model.py`    | `MeanScaleHyperprior` (arch 1), `GroupedHyperprior` (arch 2), the shared `code_y()` coding path, checkpoints |
| `data.py`     | random-patch training set, whole-picture evaluation set |
| `prepare.py`  | builds a training set: JPEG-quality filter, evaluation-set exclusion, near-duplicate removal, random antialiased downscale, covering tiles, flat-tile filter, `manifest.tsv` |
| `unparquet.py` | extracts the pictures of a parquet file (how ModelScope mirrors Kodak) as PNG, refusing lossy entries |
| `train.py`    | one rate point: `L = λ·255²·MSE + bpp`, Adam, separate aux optimiser for the z quantiles |
| `export.py`   | writes the `.bin` weight + table file for the C decoder |
| `codec.py`    | reference `.nic` encoder / decoder |
| `metrics.py`  | SSIM, MS-SSIM and PSNR in torch, same numbers as skimage / the literature |
| `selftest.py` | prepare filters, rANS round trip, metrics, Swin masks, a training step and encode/decode agreement for both architectures — no data needed |

## Usage

Run from `python/`:

```bash
pip install -r nic/requirements.txt
python3 -m nic.selftest

# 1. training set, keeping the evaluation sets out
python3 -m nic.prepare data/train /data/clic /data/div2k --exclude data/kodak --tile 512

# 2. one rate point; repeat for each λ
#    MSE: 0.0018 0.0035 0.0067 0.0130 0.0250 0.0483
#    --arch grouped (default) or hyperprior
python3 -m nic.train --train-dir data/train --val-dir data/kodak \
        --lambda 0.0130 --out runs/q4

#    an SSIM-tuned point: L = λ·255²·MSE + bpp + λ_s·(1 - MS-SSIM)
#    w = 0.05 measured as too small to matter; see "Loss" before using it
python3 -m nic.train --train-dir data/train --val-dir data/kodak \
        --lambda 0.0130 --lambda-ssim 0.05 --out runs/q4_ssim

# 3. weights for C, and the reference coder
python3 -m nic.export runs/q4/best.pth runs/q4/nic.bin
python3 -m nic.codec encode runs/q4/best.pth kodim01.png kodim01.nic
python3 -m nic.codec decode runs/q4/best.pth kodim01.nic kodim01_dec.png
```

## From download to a first model

The first models are DIV2K only, 100k steps at λ = 0.0130, validated on
Kodak; both sets come from ModelScope.  Peak disk use is about 11 GB.
Training time per 100k steps on an M5 Max (MPS):

| arch | parameters | batch 16 | batch 8 |
|:-----|-----------:|---------:|--------:|
| 1 hyperprior | 6.8M | 3.1 h | 1.7 h |
| 2 grouped | 10.2M | 5.8 h | 3.2 h |

| Set | ModelScope repo | Notes |
|:----|:----------------|:------|
| DIV2K train | [`modelscope/DIV2K`](https://www.modelscope.cn/datasets/modelscope/DIV2K) | `train.zip`, 4.46 GB: `train/DIV2K_train_HR/` holds the 800 HR pictures, the bicubic ×2 pictures beside them are not used.  Academic research only, so the weights are too. |
| Kodak 24 | [`danjacobellis/kodak`](https://www.modelscope.cn/datasets/danjacobellis/kodak) | one 11 MB parquet; the `kodimXX.png` entries are lossless WebP (VP8L), so the extracted PNGs are exact. |

```bash
# 0. environment
python3 -m venv ~/venvs/nic
~/venvs/nic/bin/pip install -r ~/wjj/ffpic/python/nic/requirements.txt

# 1. DIV2K, HR pictures only
mkdir -p ~/datasets/nic && cd ~/datasets/nic
curl -L -C - -o div2k_train.zip \
  https://www.modelscope.cn/datasets/modelscope/DIV2K/resolve/master/train.zip
#   or: pip install modelscope && modelscope download --dataset modelscope/DIV2K train.zip --local_dir .
unzip -q div2k_train.zip 'train/DIV2K_train_HR/*' -d div2k && rm div2k_train.zip

# 2. Kodak
curl -L -o kodak.parquet \
  https://www.modelscope.cn/datasets/danjacobellis/kodak/resolve/master/data/validation-00000-of-00001.parquet
cd ~/wjj/ffpic/python
~/venvs/nic/bin/python -m nic.unparquet ~/datasets/nic/kodak.parquet ~/datasets/nic/kodak

# 3. training set: 512 x 512 tiles, Kodak kept out
~/venvs/nic/bin/python -m nic.prepare ~/datasets/nic/train ~/datasets/nic/div2k \
  --exclude ~/datasets/nic/kodak --tile 512

# 4. train; caffeinate keeps the Mac awake
mkdir -p runs
#    arch 2, the one meant for use
caffeinate -i ~/venvs/nic/bin/python -m nic.train --arch grouped \
  --train-dir ~/datasets/nic/train --val-dir ~/datasets/nic/kodak \
  --lambda 0.0130 --steps 100000 --workers 8 --out runs/grouped_q4 2>&1 | tee runs/grouped_q4.log
#    arch 1, the baseline to compare against
caffeinate -i ~/venvs/nic/bin/python -m nic.train --arch hyperprior \
  --train-dir ~/datasets/nic/train --val-dir ~/datasets/nic/kodak \
  --lambda 0.0130 --steps 100000 --workers 8 --out runs/hyper_q4 2>&1 | tee runs/hyper_q4.log
```

On an NVIDIA GPU add `--device cuda --amp bf16` (keep `--batch 16`; see
Throughput).  The DIV2K + Kodak runs that produced the numbers below are
reproduced with:

```bash
python3 -m nic.train --arch grouped   --lambda 0.0130 --steps 100000 \
        --batch 16 --patch 256 --workers 12 --device cuda            --out runs/grouped_q4_ssim0
python3 -m nic.train --arch grouped   --lambda 0.0130 --lambda-ssim 0.05 --steps 100000 \
        --batch 16 --patch 256 --workers 12 --device cuda --amp bf16 --out runs/grouped_q4_ssim
python3 -m nic.train --arch hyperprior --lambda 0.0130 --steps 100000 \
        --batch 16 --patch 256 --workers 12 --device cuda --amp bf16 --out runs/hyper_q4
```

Measured on Kodak 24, 100k steps, DIV2K 512 tiles:

| arch | loss | amp | bpp | PSNR | SSIM | MS-SSIM |
|:-----|:-----|:----|----:|-----:|-----:|--------:|
| 2 grouped | MSE | fp32 | 0.4854 | 33.17 | 0.9006 | 0.9771 |
| 2 grouped | MSE + 0.05·(1-MS-SSIM) | bf16 | 0.4908 | 33.18 | 0.9006 | 0.9774 |
| 1 hyperprior | MSE | bf16 | 0.5147 | 32.62 | 0.8962 | 0.9765 |

Every 5000 steps the model is evaluated on Kodak; the best one is
`best.pth` in the run directory, the latest `last.pth` (resume with `--resume`).
The validation line reports bpp, PSNR, SSIM and MS-SSIM over the whole
pictures, with 8-bit samples (rgb-baseline), plus the loss value it ranks
`best.pth` by.  Cost per validation pass on a GPU: about 1.0 s for arch 2,
0.7 s for arch 1, of which SSIM + MS-SSIM are 0.09 s / 0.14 s over 24 Kodak
pictures (4-6 ms per picture).

## Loss

`L = λ·255²·MSE + bpp`, the standard RD objective, so numbers compare with
Ballé/CompressAI.  `--lambda-ssim w > 0` adds `w·(1 - MS-SSIM)`:

    L = λ·255²·MSE + bpp + w·(1 - MS-SSIM)

That trades PSNR for SSIM/MS-SSIM, as perceptual-quality codecs do; keep the
MSE term, or PSNR collapses.  The training-side MS-SSIM is the same window and
constants as the reported one but is differentiable: no rounding, and an eps
inside the fractional power so a contrast term of zero still has a finite,
non-zero gradient — training starts from a near-constant reconstruction,
exactly where the reported metric's clamp would kill the gradient.  It costs
about 8% throughput (arch 2: 5.8 -> 5.3 it/s at batch 16).  A run's rate
point is the pair (λ, w); checkpoints record both.

**Pick w by measurement, not by taste.**  At λ = 0.0130, w = 0.05 changed
nothing on Kodak over 100k steps: MS-SSIM 0.9774 vs 0.9771 and PSNR 33.18 vs
33.17 for the MSE-only run, at 1% higher bpp.  The term is present but its
gradient is dwarfed by `λ·255²·MSE` at that weight; if SSIM is the goal, w
needs to be one to two orders of magnitude larger and the run re-validated.

## Throughput

Raising `--batch` does not help.  On an RTX 4000 Ada the step time grows
linearly with batch, so pictures per second stay flat at about 45 (fp32)
while memory goes from 3.3 GB (batch 16) to 12.6 GB (batch 64).  The card is
already at 100% utilisation.

`--amp bf16` is the useful lever, and it raises **pictures per second**, not
steps per second — so keep `--batch 16` to turn that into a shorter run:

| config | steps/s | img/s | 100k steps |
|:-------|--------:|------:|-----------:|
| fp32, batch 16 | 5.8 | 93 | 4.8 h |
| **bf16, batch 16** | **9.1** | **146** | **3.05 h** |
| bf16, batch 32 | 4.7 | 150 | 5.9 h |

bf16 batch 32 has the same picture throughput as batch 16 but each step does
twice the work, so the same 100k-step budget takes nearly twice as long and
sees twice the data — not comparable to the other runs.  A 100k-step fp32
run and a 100k-step bf16 run at batch 16 reached the same Kodak numbers
(PSNR 33.17 vs 33.18, SSIM identical), so bf16 costs no measurable quality.

Autocast covers the training forward/backward only:

- validation and the reference coder stay fp32, because the entropy model's
  float mean and scale choose the CDF table.  A bf16 forward moves `x_hat` by
  up to 7e-2 and the y likelihood by a large relative amount where it is near
  zero — harmless as a gradient approximation, not harmless in a bitstream;
- the loss terms are cast back to fp32.  bpp sums log2 of likelihoods down to
  1e-9 and the SSIM loss has a fractional power near zero, both of which bf16
  would round away;
- bf16 needs no GradScaler (`--amp fp16` adds one).  Training is bit-exact
  neither across batch sizes nor against fp32, so treat a bf16 run as its own
  configuration and record `amp` with the checkpoint (it is).

## Architectures

Both code z with the factorised model and y with a Gaussian from the
16-bit tables.  y is coded through one `code_y(y, hyper, coder)` per model,
shared by encoder and decoder, so they cannot disagree on symbol order or
table choice.

**arch 1, `MeanScaleHyperprior`** (stage 0): GDN transforms, `h_s(z_hat)` gives
the mean and scale of every latent directly; y is coded channel, row, column.

**arch 2, `GroupedHyperprior`** (stage 1), aimed at compression and speed
together:

- *Transforms*: residual bottleneck blocks at every resolution (cheap in C
  and on GPU), two Swin window attention blocks (window 8, the second
  shifted) only on the 1/16 latent, where attention is affordable.
- *Entropy model, "MTP style"*: y splits into channel groups (16, 16, 32, 64,
  64 for M = 192), each into two checkerboard halves.  Like multi-token
  prediction, one shared trunk is computed once (`h_s(z_hat)`) and a light
  head per group predicts a whole group half at a time:
  `head_k([trunk, cc_k(earlier groups), sc_k(anchors of group k)])`, anchors
  with the spatial context zeroed.  Decoding takes 10 light steps instead of
  one network pass per latent.  Speculative decoding does not carry over:
  every symbol needs its exact distribution on both sides.
- y is coded group by group, anchors ((row + col) even) then the rest, each
  half channel, row, column.

Everything that feeds a scale (`h_s`, `cc_k`, `sc_k`, the heads) must become
an integer network before streams decode across platforms; the light heads
keep that tractable.

## Preparing data

`prepare.py` decides which pictures go in, then writes them:

- **JPEG quality**: a JPEG whose luma table implies quality below 85 is dropped.
- **Evaluation sets**: a picture within 8 bits (64-bit dHash) of anything under
  `--exclude` is dropped.  On Kodak, unrelated pictures are at least 18 bits
  apart, while a resized JPEG q75 copy of the same picture is 0 bits away.
- **Near duplicates**: within 3 bits of a picture already kept, in source path
  order; a banded index keeps this fast for large sets.
- **Downscale** by a random factor in [0.5, 1] with Lanczos, which hides JPEG
  blocking; the factor is seeded from the path, so reruns give the same set.
- **Tiles** (`--tile`): they cover the whole picture, evenly spaced and
  overlapping where the size is not a multiple; tiles with a mean luma
  gradient below 0.5 (sky, blank walls) are dropped.
- **`manifest.tsv`** records every file's source, scale factor and box.

## Training data

Kodak, CLIC test and Tecnick are for evaluation only; keep them out of the
training directories.

| Set | Size | Licence |
|:----|:-----|:--------|
| CLIC 2020–2022 train (professional + mobile) | ~2k, 2K | Unsplash-sourced, research |
| DIV2K train | 800, 2K | academic research only |
| Flickr2K | 2650, 2K | research |
| Unsplash Lite | ~25k | Unsplash License |
| Open Images V7, long side ≥ 1024 subset | 200–300k | per image CC BY 2.0 — the choice if the weights must be commercially usable |
| COCO 2017 | ~120k | per image CC |
| screen content (SCID, own screenshots) | small | varies |

## Bitstream and determinism

`codec.py` and `export.py` document the `.nic` container and `.bin` layout;
`coding/nic_format.h` is the C mirror of both, with the field offsets, magic
numbers, dtype and arch ids in one place.  `tests/test_nic_format.c` parses
files written by Python and reads every field at the offsets the header
names, so the two descriptions cannot drift apart silently.

The CDF tables are computed once in float64 and shipped as integers, so the
C side never evaluates a Gaussian or the factorised density.  The rANS coder
is fixed: both `coding/rans.c` and `python/nic/rans.py` are validated byte for
byte against each other (`tests/test_rans.c` re-encodes the Python golden
stream and compares the bytes), so an encoder written on either side
interoperates with a decoder on the other.

**Open issue:** the decoder recomputes mean and scale from z_hat with `h_s` in
floating point, and picks a table by comparing scales.  Any cross-platform
difference there desynchronises the rANS stream.  Before the C decoder
interoperates, `h_s` gets quantisation-aware training into an int8 / int32
integer network (Ballé et al. 2019, *Integer networks for data compression
with latent-variable models*).  `g_s` can stay floating point and run on the
GPU: errors there only cost quality.

Rounding is `torch.round` (half to even); a C encoder must use `rint`.
