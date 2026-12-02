# NIC — design, references, and how to replace a part

How `python/nic` is put together, which published work each piece follows,
and what has to change in order to swap a transform, an entropy model or an
architecture without breaking the bitstream or the C decoder.

This is the design record; `README.md` is the usage guide.

## 1. References

Every design choice below is either taken from, or deliberately simplified
from, one of these.  Where something is simplified the text says so, because
the simplification is what makes a hand-written C port tractable.

### Learned-image-compression backbone

| Piece | Follows | Where |
|:------|:--------|:------|
| Analysis/synthesis as a transform, quantise, entropy-code the latents | Ballé, Laparra, Simoncelli, *End-to-end optimized image compression* (ICLR 2017) | `model.py` `g_a` / `g_s` |
| Factorised entropy model over the hyper-latents `z` | Ballé, Minnen, Singh, Hwang, Johnston, *Variational image compression with a scale hyperprior* (ICLR 2018) | `entropy.py` `EntropyBottleneck` |
| Hyperprior gives the mean and scale of `y` | same paper, the conditional Gaussian | `entropy.py` `GaussianConditional`, `model.py` `y_likelihoods` |
| `λ·255²·MSE + bpp` and the λ values | as in CompressAI's mean-scale hyperprior, so numbers compare | `train.py` |
| A learned, *integer*, entropy coder rather than a trained one | the practice of shipping CDF tables as integers (Ballé et al. 2019, *Integer networks for data compression with latent-variable models*) | `entropy.py` `pmf_to_cdf`, `export.py` |

### Transforms and layers (arch 2)

| Piece | Follows | Simplification |
|:------|:--------|:---------------|
| GDN / IGDN normalisation | Ballé et al. 2018 (GDN), Johnston et al. 2019 (simplified GDN) | the *simplified* form: `x / (β + Σγ|x|)`, no square or square root, so a fixed-point port is a multiply-add |
| Residual bottleneck blocks at every resolution | ELIC's residual blocks (He et al.'s ResNet bottleneck) | half-width bottleneck, three convs |
| Swin window attention, shifted in the second block | Liu et al., *Swin Transformer* (ICCV 2021) | window 8, two blocks, only on the 1/16 latent; relative-position bias exported as a dense `(heads, n, n)` table so C does not rebuild indices |
| Sub-pixel convolution upsampling | Shi et al., *Real-Time Single Image and Video Super-Resolution Using an Efficient Sub-Pixel CNN* (ESPCN, 2016) | used instead of transposed conv: regular memory access, no checkerboard artefacts |

### Entropy model (arch 2)

| Piece | Follows | Simplification |
|:------|:--------|:---------------|
| Channel grouping, small groups first | ELIC's channel-wise autoregressive model | groups `16,16,32,64,64` for M = 192 |
| Checkerboard (two-pass) spatial context | He et al., *Checkerboard Context Model for Efficient Learned Image Compression* (CVPR 2021) | each group split into anchors `(row+col) even` and the rest |
| One shared trunk, light per-group heads predicting a whole half | the *multi-token prediction* (MTP) idea from the ELIC / MTP line of work: many symbols from one network pass | 10 light steps per picture instead of one network pass per latent; heads are 1×1 convs |
| Table chosen by the predicted scale | the scale-indexed CDF of Ballé et al. 2018 | 64-entry scale table, smallest table ≥ the predicted scale |

### Coder and container

| Piece | Follows | Note |
|:------|:--------|:-----|
| rANS | Ryg's `ryg_rans` byte variant (32-bit state, 16-bit frequencies, byte renormalisation) | matching the reference byte for byte is a hard requirement; see `README.md` |
| Escape for out-of-table symbols | our own | CDF ends in one escape symbol, then 4-bit bypass nibbles carrying a zigzag payload |
| Container | our own, **not** an ISO format | `coding/nic_format.h`; deliberately not HEIF/BMFF |

### Metrics

| Piece | Follows |
|:------|:--------|
| SSIM | Wang, Bovik, Sheikh, Simoncelli, *Image Quality Assessment: From Error Visibility to Structural Similarity* (IEEE TIP 2004) |
| MS-SSIM | Wang, Simoncelli, Bovik, *Multiscale Structural Similarity for Image Quality Assessment* (Asilomar 2003) |
| Reference values for both | `skimage.metrics.structural_similarity` with Gaussian weights; MS-SSIM against an independent numpy/scipy implementation |

### What is **not** ISO-standard

There is no ISO-conformant learned codec here.  JPEG AI (ISO/IEC 6048) is a
moving target with a different architecture and a self-describing
weight-in-bitstream model; VVC/HEVC (ISO/IEC 23090-3, 14496-10) are fixed
algorithms.  This project is the second kind of design (fixed network shape,
weights carried beside the stream) with none of the standardisation.  The
`.nic` container cannot be played by anything but this code.

## 2. Structure

```
 pixels ── g_a ──► y ── quantise ── rANS ──► .nic
                      ▲   ▲            │
                 h_a ─┘   │ entropy    │  (fixed, never trained)
              z ─► rANS   │ params     │
                      ▲                ▼
                 h_s ──┘           decode ──► y_hat ── g_s ──► pixels
```

What is trained (`model.py`, `train.py`) versus what is fixed:

| Trained | Fixed |
|:--------|:------|
| `g_a`, `g_s` (transforms) | rANS encoder/decoder (`rans.py`, `coding/rans.c`) |
| `h_a`, `h_s` (hyperprior) | CDF integer quantisation (`pmf_to_cdf`) |
| entropy parameters: `EntropyBottleneck` matrices / biases / factors, and arch 2's `cc` / `sc` / `head` convs | the Gaussian scale table: a fixed 64-entry buffer (`default_scale_table`), not trained |
| `entropy_bottleneck.quantiles` (separate optimiser) | container layout (`nic_format.h`) |
| | symbol order inside a stream (`code_y`) |

Module map:

| File | Role |
|:-----|:-----|
| `layers.py` | GDN, sub-pixel conv, ResBottleneck, Swin block, gradient-preserving `lower_bound` |
| `entropy.py` | factorised `EntropyBottleneck`, `GaussianConditional`, `pmf_to_cdf` |
| `model.py` | the two architectures, the shared `code_y` path, checkpoint I/O |
| `rans.py` | reference rANS |
| `export.py` | `.bin` serialisation (weights + integer tables) |
| `codec.py` | `.nic` encode / decode |
| `metrics.py` | SSIM / MS-SSIM / PSNR |
| `train.py`, `data.py`, `prepare.py` | training loop and data |
| `selftest.py` | the checks that need no dataset |

## 3. The interfaces that make parts replaceable

These are the seams.  Replace a part by satisfying the seam, not by editing
the callers.

### 3.1 Architecture seam — `model.py`

A model is a subclass of `_Base` that provides:

```
forward(x)            -> {"x_hat": B,3,H,W, "likelihoods": {"y":…, "z":…}}
y_likelihoods(y, h)   -> (y_hat, likelihood)
code_y(y, hyper, coder) -> y_hat          # the ONE coding path, both sides
config()              -> dict             # reconstructs the model
meta()                -> list[int32]      # arch id + config, for C
export_tensors()      -> [(name, tensor)] # everything C needs, by name
```

`forward`'s `y_likelihoods` may compute the mean/scale however it likes;
what must not change is `code_y`.  It is used by the encoder with a writer
coder and by the decoder with a reader coder, so encoder and decoder cannot
disagree on symbol order or table choice.  A new architecture implements
`code_y` once and both sides get it.

Register it:

```
ARCH_MEAN_SCALE = 1      # existing, stable ids — never renumber
ARCH_GROUPED    = 2
ARCHS[new_id]   = NewModel          # model.py
ARCH_NAMES["new-name"] = new_id      # train.py --arch
```

The arch id is written into `meta` and read by `coding/nic.c`; a new id makes
the C decoder answer `-ENOTSUP` until its synthesis half is ported, which is
the intended hand-off (see `test_nic_format.c`).

### 3.2 Entropy seam — `entropy.py`

Two independent models:

- `EntropyBottleneck(ch).forward(z) -> (z_hat, likelihood)` for the
  hyper-latents; `build_tables() -> (medians, offsets, cdfs)`.
- `GaussianConditional.forward(y, mean, scale)`, `scale_index(scale)`,
  `build_tables() -> (scale_table, offsets, cdfs)`.

Both `build_tables` emit integer CDFs through `pmf_to_cdf`, which is the only
place a density becomes frequencies.  Swapping an entropy model means
providing these two methods with the same shapes; `export.py` and `codec.py`
do not otherwise know what is inside.

The **contract with C**: the tables are computed once in float64 and shipped
as integers.  C never evaluates a Gaussian or the factorised density.  Any new
entropy model must keep that property, or `coding/nic.c` grows a floating
exp/log path and the cross-platform guarantee weakens.

### 3.3 Export seam — `export.py`

`collect(model)` produces the tensor list; `serialize` writes the `.bin`.
`export_tensors()` on the model decides *what* goes in.  arch 1 names
conv/GDN tensors explicitly; arch 2 dumps every `state_dict` parameter by its
PyTorch name and flattens the attention relative-position table into a dense
`(heads, n, n)` bias.

To add tensors, add them in `export_tensors`; do not change `serialize`.
`model_id` is the SHA-256 prefix of the whole `.bin`, so any tensor change
changes the id and old streams are rejected rather than mis-decoded.

### 3.4 Container seam — `codec.py` + `coding/nic_format.h`

The header is the single description of `.nic` and `.bin`; Python mirrors it
and `tests/test_nic_format.c` checks the C parser reads the same field
offsets.  A format change updates `nic_format.h`, `codec.py`'s `_HEADER`, and
bumps `NIC_STREAM_VERSION`; the test then fails on whichever side was missed.

`rate_idx` is one informational byte, the encoder's rate point.  It is not
used for decoding; multi-rate models would put their selector here.

### 3.5 Coder seam — `rans.py` / `coding/rans.c`

Fixed by design.  The interface `code(q, idx)` (writer or reader) is what
`code_y` sees; `_Encoder` / `_Decoder` in `codec.py` adapt rANS to it.  A
different entropy coder would reimplement that adapter, but it must remain
byte-identical between Python and C — `tests/test_rans.c` is the guard.

## 4. Replacing a part: worked cases

**A different transform (e.g. bigger ResNet, no Swin).** Subclass `_Base`,
set `g_a` / `g_s`, keep `forward`, `y_likelihoods`, `code_y`, `config`,
`meta`, `export_tensors`.  Assign a new arch id.  Training and the Python
codec work at once; the C decoder needs the new layer ported.

**A different entropy model (e.g. a fully autoregressive spatial model).**
Provide `y_likelihoods` and `code_y` that visit symbols in a new order; the
C side must reproduce that order exactly, so keep it simple and deterministic
(row/column/channel order as now, or the checkerboard two-pass).

**A different rate point.** No code change: `--lambda` per `train.py`; the
`.nic` `rate_idx` byte records which.

**A change to what the C decoder sees.** Only `export_tensors()` and
`nic_format.h`; `serialize` and the coder stay put.

## 5. What is deliberately fixed, and why

- **rANS, byte for byte.** A cross-platform guarantee that two independent
  implementations agree is only possible if both are exercised on the same
  golden stream; that is `test_rans.c`.
- **Integer CDF tables in the file.** So the C side never re-derives a
  density and rounding differences cannot desynchronise a stream.
- **The symbol order in `code_y`.** Encoder and decoder sharing one function
  is the only robust way to keep them aligned.

## 6. The integer scale path

The float scale path is not portable: h_s and the group heads accumulate in
different orders in PyTorch and C, differing by ~4e-6 relative, which on a
768x512 picture crosses a CDF-table boundary for a few of the ~290k symbols and
desynchronises the stream.  A relative dead band around each boundary only
moved the failure to the next near-boundary symbol.

The fix (intops.py, intmodel.py, intscale.py, coding/nic_int.c) runs exactly the
networks that produce a *scale* — h_s, cc, sc, the group heads — as int8
convolutions: int8 weights and activations, int32 accumulation, int8 output via
a 64-bit multiply and a round-half-to-even shift.  This is bit-exact across
implementations because integer accumulation is exact and order-independent,
and the only int<->float steps are single IEEE operations (quantise the input,
dequantise the output), each correctly rounded.

g_s needs none of that exactness — it affects the picture, never the bitstream —
but the same machinery runs it anyway for speed.  The four sub-pixel convs and
the nine residual bodies go through int8 chains (the residual add is one float
op); the two Swin blocks stay float.  On kodim01 (768x512, one core, AVX2) the
C decode goes from 5.57 s before g_s was integerised to 3.54 s; with the scalar
fallback (NIC_NO_SIMD=1) it is 4.62 s, so the SIMD paths are worth about 1.1 s
of that.  The C picture now matches Python's integer-reference decode exactly
(2.2 M samples, max diff 0).  Those chains are marked `gss*` / `gsr*` in the integer block; a block
without them still loads and uses the float primitives.

It is training-free post-training quantisation (per-tensor activations,
per-output-channel weights, calibrated on a few pictures).  Measured cost on the
trained DIV2K model: about +4% bpp.  The integer block is appended to the float
model as a second NICW block in the .bin; its presence ("intmeta") switches the
C decoder to the integer path.  C and Python agree bit for bit: the h_s chain
matches to the last bit and a full real-model stream decodes to the Python
integer-reference picture exactly (max pixel diff 0).

## 7. arch 1 versus arch 2

Both share the same coding skeleton — an analysis transform g_a to y, a
hyper-latent z from h_a, a factorised model for z, a conditional model for y,
and the synthesis transform g_s — and differ in the transforms and in how much
context the y model uses.  arch 2 is the one meant for use; arch 1 is the
baseline it is measured against.

| | arch 1 MeanScaleHyperprior | arch 2 GroupedHyperprior |
|:--|:--|:--|
| transforms g_a / g_s | 3 x [conv5x5/2, GDN], sub-pixel synthesis | conv + ResBottleneck x3 per stage, Swin window attention (2 blocks, second shifted) on the 1/16 latent |
| normalisation | GDN / IGDN | none; residual blocks |
| y entropy model | hyperprior gives every mean/scale in one pass | grouped checkerboard: 5 channel groups, each in two halves (anchors, then the rest) |
| context for y | h_s(z_hat) only | h_s(z_hat) + channel context cc (earlier groups) + spatial context sc (this group's anchors) |
| coding steps per picture | 1 network pass | 10 light head passes (5 groups x 2 halves) |
| parameters | 6.81 M | 10.20 M |
| exported float .bin | 27.3 MB | 41.4 MB (+3.55 MB integer block) |

Measured on Kodak 24, lambda = 0.0130, 100k steps, DIV2K 512 tiles:

| | arch 1 | arch 2 |
|:--|--:|--:|
| bpp | 0.5147 | **0.4854** |
| PSNR | 32.62 | **33.17** |
| SSIM | 0.8962 | **0.9006** |
| MS-SSIM | 0.9765 | **0.9771** |

arch 2 reaches a higher PSNR at a lower bpp — the grouped checkerboard model
conditions each symbol on neighbours already decoded, which is where the gain
comes from.  The cost is size (+50% parameters), serial coding (10 steps
instead of one pass) and a slower decoder.

## 8. How the model reaches the C decoder

A .nic stream carries only a model id (the first 8 bytes of SHA-256 over the
.bin), not the weights.  The decoder gets the weights separately and checks
that the ids match.  The path from file to decoded picture:

1. **Find the model.**  In ffpic, format/nic.c reads the .bin named by the
   NIC_MODEL environment variable, or beside the stream with the same stem
   (foo.nic -> foo.bin).  The Python reference codec takes the checkpoint
   directly.

2. **Parse the directory.**  nic_parse_dir (coding/nic_common.c) walks one or
   more consecutive NICW blocks and fills a flat tensor_dir: name, dtype,
   shape and a pointer into the buffer.  The float model is the first block;
   the integer scale-net block, written by intscale.export_scale_net_bytes, is
   a second block appended after it.  dtypes are f32 (0), i32 (1), i8 (2),
   i64 (3).

3. **Read "meta".**  An i32 tensor at the head of the float block:
   arch 1 is [1, N, M]; arch 2 is [2, N, M, heads, window, ctx, hidden,
   res_blocks, ngroups, groups...].  Its first entry selects the branch.

4. **Load the weights by name.**
   - arch 1 (nic.c): h_s / g_s convs and GDN pairs by their state_dict names,
     into fixed-size struct nic_conv / struct nic_gdn arrays.
   - arch 2 (nic_grouped.c, nic_grouped_load): Swin blocks (LayerNorm, qkv,
     proj, the dense relative-position bias, mlp), the sub-pixel stages, the
     ResBottleneck arrays, and the per-group cc / sc / head convs, into
     struct nic_grouped.
   - both then call nic_load_entropy, which fills the medians and the eb / gc
     integer CDF tables (offsets, per-channel symbol counts and the CDFs).

5. **Load the integer scale block, if present.**  nic_int_present looks for an
   "intmeta" tensor; if found, nic_int_load (coding/nic_int.c) reads every
   chain's int8 weights, per-channel scales, integer biases, fixed-point
   multipliers and activation scales into struct nic_int_net, and sets
   has_int_net.  Absent, the decoder uses the float scale path.

6. **Record the id.**  nic_set_id hashes the whole .bin; every later
   nic_decode call compares the stream's header id against it and refuses a
   stream made for another model (-EINVAL).  Because the id covers the integer
   block too, a stream and the model it was coded with must travel together.

7. **Decode.**  nic_decode (nic.c) parses the header, checks the id, then
   dispatches: arch 1 to decode_mean_scale, arch 2 to nic_grouped_decode.
   The arch 2 decode reads z, runs h_s (float, or the integer chain when
   has_int_net), then the grouped y decode, then g_s: int8 for the sub-pixel
   stages and residual bodies when the block carries them (has_gs), float for
   the Swin blocks and as the fallback.

The weights are read into malloc'ed copies owned by struct nic_model; the
.bin buffer itself is not retained.  nic_model_free releases everything,
including the integer net.

## 9. Export size and int8 weight quantisation

`export_bytes` takes `decoder` and `quantise` flags that shrink the .bin the C
decoder loads, with measured effect on Kodak kodim01 (arch 2, integer path):

| export | what it drops | .bin |
|:--|:--|--:|
| default | — | 41.4 MB |
| `decoder=True` | g_a and h_a (encoder-only; the decoder never reads them) | 26.9 MB |
| `decoder=True, quantise=True` | also stores 4D conv weights as int8 + a per-output-channel scale | 7.1 MB |

Plus the 3.55 MB integer scale block, the smallest full decoder is about
10.7 MB.  `quantise` multiplies the weights back to float at load, so the
compute is still float; only the stored weights are rounded.  Measured cost:
g_s weights at per-channel int8 move Kodak PSNR by under 0.03 dB, and a
decoded kodim01 is within 2 LSB of the unquantised Python decode (a C float
conv with a different summation order adds the second LSB).  2D linear layers
(Swin attention and MLP) are left fp32 -- a small share, and it keeps the C
reader's linear path unchanged.

The model id is the SHA-256 prefix of whatever bytes are exported, so the
stream's id only matches a .bin made with the same flags.  `Codec` takes the
same `decoder` / `quantise` flags and hashes them into its id, so a stream and
the .bin it needs stay paired; a mismatch is refused at decode (-EINVAL).
