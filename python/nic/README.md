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
| `prepare.py`  | builds a training set from raw collections (JPEG-quality filter, random antialiased downscale, dedupe) |
| `train.py`    | one rate point: `L = λ·255²·MSE + bpp`, Adam, separate aux optimiser for the z quantiles |
| `export.py`   | writes the `.bin` weight + table file for the C decoder |
| `codec.py`    | reference `.nic` encoder / decoder |
| `selftest.py` | rANS round trip, one training step, encode/decode agreement — no data needed |

## Usage

Run from `python/`:

```bash
pip install -r nic/requirements.txt
python3 -m nic.selftest

# 1. training set (sources below), output is PNG named by content hash
python3 -m nic.prepare data/train /data/clic /data/div2k /data/openimages

# 2. one rate point; repeat for each λ
#    MSE: 0.0018 0.0035 0.0067 0.0130 0.0250 0.0483
python3 -m nic.train --train-dir data/train --val-dir data/kodak \
        --lambda 0.0130 --out runs/q4

# 3. weights for C, and the reference coder
python3 -m nic.export runs/q4/best.pth runs/q4/nic.bin
python3 -m nic.codec encode runs/q4/best.pth kodim01.png kodim01.nic
python3 -m nic.codec decode runs/q4/best.pth kodim01.nic kodim01_dec.png
```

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
