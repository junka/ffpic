# NIC — neural image codec, training side

PyTorch training and the reference coder for ffpic's learned image codec.
No CompressAI: the entropy models, CDF quantisation and rANS coder are written
here so the C decoder can match them bit for bit.

Two architectures, see `model.py` and "Architectures" below: arch 1 is the
stage 0 mean-scale hyperprior, arch 2 adds ResNet + Swin transforms and a
grouped checkerboard ("MTP style") entropy model.  The C decoder in
`coding/nic.c` reads arch 1 only so far.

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
| `selftest.py` | prepare filters, rANS round trip, Swin masks, a training step and encode/decode agreement for both architectures — no data needed |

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

Every 5000 steps the model is evaluated on Kodak; the best one is
`best.pth` in the run directory, the latest `last.pth` (resume with `--resume`).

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

`codec.py` and `export.py` document the `.nic` container and `.bin` layout.
The CDF tables are computed once in float64 and shipped as integers, so the
C side never evaluates a Gaussian or the factorised density.

**Open issue:** the decoder recomputes mean and scale from z_hat with `h_s` in
floating point, and picks a table by comparing scales.  Any cross-platform
difference there desynchronises the rANS stream.  Before the C decoder
interoperates, `h_s` gets quantisation-aware training into an int8 / int32
integer network (Ballé et al. 2019, *Integer networks for data compression
with latent-variable models*).  `g_s` can stay floating point and run on the
GPU: errors there only cost quality.

Rounding is `torch.round` (half to even); a C encoder must use `rint`.
