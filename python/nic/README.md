# NIC — neural image codec, training side

PyTorch training and the reference coder for ffpic's learned image codec.
No CompressAI: the entropy models, CDF quantisation and rANS coder are written
here so the C decoder can match them bit for bit.

Stage 0 model: mean-scale hyperprior (Ballé 2018 / Minnen 2018 without the
autoregressive context), simplified GDN, sub-pixel upsampling.  See `model.py`.

## Files

| File | What it does |
|:-----|:-------------|
| `layers.py`   | simplified GDN / IGDN, sub-pixel conv, gradient-preserving lower bound |
| `entropy.py`  | factorised entropy bottleneck for z, Gaussian conditional for y, integer CDF tables |
| `rans.py`     | reference rANS (32-bit state, 16-bit frequencies, escape + 4-bit bypass) |
| `model.py`    | `MeanScaleHyperprior`, checkpoint save / load |
| `data.py`     | random-patch training set, whole-picture evaluation set |
| `prepare.py`  | builds a training set: JPEG-quality filter, evaluation-set exclusion, near-duplicate removal, random antialiased downscale, covering tiles, flat-tile filter, `manifest.tsv` |
| `unparquet.py` | extracts the pictures of a parquet file (how ModelScope mirrors Kodak) as PNG, refusing lossy entries |
| `train.py`    | one rate point: `L = λ·255²·MSE + bpp`, Adam, separate aux optimiser for the z quantiles |
| `export.py`   | writes the `.bin` weight + table file for the C decoder |
| `codec.py`    | reference `.nic` encoder / decoder |
| `selftest.py` | prepare filters, rANS round trip, one training step, encode/decode agreement — no data needed |

## Usage

Run from `python/`:

```bash
pip install -r nic/requirements.txt
python3 -m nic.selftest

# 1. training set, keeping the evaluation sets out
python3 -m nic.prepare data/train /data/clic /data/div2k --exclude data/kodak --tile 512

# 2. one rate point; repeat for each λ
#    MSE: 0.0018 0.0035 0.0067 0.0130 0.0250 0.0483
python3 -m nic.train --train-dir data/train --val-dir data/kodak \
        --lambda 0.0130 --out runs/q4

# 3. weights for C, and the reference coder
python3 -m nic.export runs/q4/best.pth runs/q4/nic.bin
python3 -m nic.codec encode runs/q4/best.pth kodim01.png kodim01.nic
python3 -m nic.codec decode runs/q4/best.pth kodim01.nic kodim01_dec.png
```

## From download to a first model

The first model is DIV2K only, 100k steps at λ = 0.0130, validated on Kodak.
Both sets come from ModelScope.  On an M5 Max (MPS, batch 16) training runs at
about 3.1 h per 100k steps.  Peak disk use is about 11 GB.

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
caffeinate -i ~/venvs/nic/bin/python -m nic.train \
  --train-dir ~/datasets/nic/train --val-dir ~/datasets/nic/kodak \
  --lambda 0.0130 --steps 100000 --workers 8 --out runs/q4_100k 2>&1 | tee runs/q4_100k.log
```

Every 5000 steps the model is evaluated on Kodak; the best one is
`runs/q4_100k/best.pth`, the latest `last.pth` (resume with `--resume`).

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
