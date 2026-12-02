### For on-hands learning, with no third-party image codec dependency

For all kinds of images, we treat the data as two parts. `format meta` and `raw coded data`.
The format meta is typically a file header (or a set of ISOBMFF boxes for HEIF-style containers)
describing layout, colour, and geometry.  The raw coded data is quantized, transformed, and
entropy coded pixel payload.

There is no secret in image compression tech.  With knowledge of these two parts, we can decode
an image all by ourselves — that is exactly what this repository does: every decoder is hand
written against the ISO / RFC specification it targets.

A suggested learning order:

```
bmp -> pnm (pbm/pgm/ppm/pam) -> gif -> tga -> png -> tiff -> jpeg -> webp -> heif -> avif
```

Each step piles one more layer of complexity on the previous.  GIF/TGA/PNM can be read before
JPEG as they do not require DCT or entropy coding.

#### Tutorial / 教程

The [wiki](https://github.com/junka/ffpic/wiki) walks through the code in that order, one lesson
at a time, in English and Chinese: read a piece of the spec, then the C that implements it.

[wiki](https://github.com/junka/ffpic/wiki) 按上面的顺序逐课讲解这份代码（中英双语）：先读一段规范，再读实现它的 C 代码。

| Part | Lessons |
|:--|:--|
| Getting started | [1 · images and pixel display](https://github.com/junka/ffpic/wiki/Lesson1) |
| Legacy formats | [2 · BMP and SDL](https://github.com/junka/ffpic/wiki/Lesson2) · [3 · BMP RLE](https://github.com/junka/ffpic/wiki/Lesson3) · [4 · PNG and deflate](https://github.com/junka/ffpic/wiki/Lesson4) · [5 · GIF and LZW](https://github.com/junka/ffpic/wiki/Lesson5) |
| JPEG | [6 · parse](https://github.com/junka/ffpic/wiki/Lesson6) · [7 · decode, transform, colour](https://github.com/junka/ffpic/wiki/Lesson7) · [8 · recap and successor formats](https://github.com/junka/ffpic/wiki/Lesson8) |
| WebP | [9 · container](https://github.com/junka/ffpic/wiki/Lesson9) · [10 · VP8 decoding](https://github.com/junka/ffpic/wiki/Lesson10) · [11 · prediction and loop filter](https://github.com/junka/ffpic/wiki/Lesson11) |
| HEIF / HEVC | [12 · HEIF container](https://github.com/junka/ffpic/wiki/Lesson12) · [13 · reading and parsing H.265](https://github.com/junka/ffpic/wiki/Lesson13) · [14 · decoding, function by function](https://github.com/junka/ffpic/wiki/Lesson14) · [15 · putting it together](https://github.com/junka/ffpic/wiki/Lesson15) |
| Acceleration | [16 · SIMD and performance](https://github.com/junka/ffpic/wiki/Lesson16) · [17 · GPU with OpenCL](https://github.com/junka/ffpic/wiki/Lesson17) |
| Further topics | [18 · encoders and the neural codec](https://github.com/junka/ffpic/wiki/Lesson18) |

#### Supported File Formats

`Status` column convention:

| Value | Meaning |
|:-----|:--------|
| Full   | Reads pixels end-to-end and produces a decoded frame |
| Container + header only | Parses the file container and codestream headers, but does **not** reconstruct pixels |
| Partial | Produces pixels for a subset of the input space only |
| Skeleton | Probes and parses a handful of fields, no pixel output; may still have known correctness risks |
| Probe-only | Detects the format and walks the XML tree; does **not** rasterize |

| Name  |          Status          | Notes |
|:-----:|:------------------------:|:------|
|  GIF  |            Full           | Graphics Interchange Format: static and animated; frames are composed on the logical screen honouring the 89a disposal methods, transparent-colour index and interlace flag, and carry their delay time as the frame duration.  As in ffmpeg, the canvas (and a frame disposed to the background) is transparent when that frame has a transparent index, the background colour otherwise |
|  PNG  |            Full           | Portable Network Graphics: every colour type and bit depth (1–16), palette and `tRNS` transparency, Adam7 interlace; decoded to B,G,R,A |
|  BMP  |            Full           | Microsoft BMP: 1/4/8 bit palette, 16/24/32 bit, RLE4/RLE8, bitfields, OS/2 headers |
|  PBM  |            Full           | Portable BitMap (black/white) |
|  PGM  |            Full           | Portable GrayMap |
|  PPM  |            Full           | Portable PixelMap |
|  PAM  |            Full           | Portable Arbitrary Map: every standard TUPLTYPE (BLACKANDWHITE, GRAYSCALE, RGB, each with or without alpha), MAXVAL up to 65535 |
|  TGA  |            Full           | Truevision Targa |
| TIFF  |            Full           | Tag Image File Format, little- (II) and big-endian (MM): 8-bit RGB / grey / bilevel strips, uncompressed, LZW or PackBits, horizontal predictor |
|  JPG  |            Full           | JPEG: baseline, sequential and progressive, 8-bit, DC and AC Huffman tables |
|  ICO  |            Full           | Windows icon / cursor: the largest entry, PNG compressed or a 1/4/8/24/32 bit BMP with its AND mask as alpha |
|  EXR  |          Partial          | OpenEXR single-part scanline images: half/float/uint R, G, B, A, Y channels, uncompressed, RLE, ZIPS or ZIP; clipped to [0, 1] and sRGB encoded.  Tiled, multipart, deep and PIZ/PXR24/B44/DWA files are refused |
| WEBP  |            Full           | Google WebP stills: lossy (VP8) with its `ALPH` alpha plane (raw or VP8L-compressed, all four filters), and lossless (VP8L) with alpha; VP8L meta Huffman codes and animation (`ANIM`/`ANMF`) are not implemented |
| HEIF  |            Full           | HEIF / HEVC: still image (H.265 intra) plus animated-track decode from `moov`/`stbl`; animated sequences must be all-intra (limits under Known Limitations below) |
| AVIF  |            Full           | AVIF: still image plus animated-track decode from `moov`/`stbl` (all-intra only); built-in AV1 intra decoder (8/10/12-bit, film grain, PQ/HLG tone map with CLLI/MDCV metadata forwarding, irot/imir/clap, alpha plane, Exif/XMP/thumbnail; uniformly spaced multi-tile items supported, non-uniform layouts explicitly -ENOTSUP) |
|  JP2  |          Partial         | JPEG 2000: built-in decoder for reversible 5-3 and irreversible 9-7 codestreams with one tile part per tile, LRCP order, a single quality layer, no SOP/EPH or code-block style flags, 8-bit, no subsampling, one or three components (plus `pclr`/`cmap` palettes); anything else is refused with `-ENOTSUP` and only the header metadata is reported |
|  PSD  |          Partial         | Adobe Photoshop: the merged composite image in bitmap, greyscale, indexed, RGB(A) or CMYK, 8/16 bit, raw or PackBits.  Layers are skipped; ZIP compressed composites and PSB are refused |
|  BPG  |          Partial         | Bellard's BPG: stills whose HEVC stream carries ordinary VPS/SPS/PPS are decoded through the HEVC decoder, including the `alpha1` auxiliary plane and `alpha2` premultiplication; files from `bpgenc`, which moves a modified SPS into the BPG header, are refused, as is animation |
|  SVG  |         Probe-only        | SVG: an in-memory XML parser builds the element tree for detection and the `picinfo` dump; **no rasterizer** |
|  NIC  |            Full           | Neural image codec: a `NIC0` stream plus a matching `.bin` model.  Weights are not in this repository — see [Neural Image Codec](#neural-image-codec-nic) below |

Every format above is exercised by the test suite and fuzzed with damaged input (see Testing
below).

[Format reference (legacy)](http://www.martinreddy.net/gfx/2d-hi.html)

#### Neural Image Codec (NIC)

`.nic` is ffpic's own learned image codec: a PyTorch model (`python/nic`) encodes a picture
into a `NIC0` stream, and a hand-written C decoder in `coding/` reconstructs it.  A stream
carries only a model id, so the weights travel separately as a `.bin`.

The trained models are published at
**[junkaX/ffpic-nic](https://www.modelscope.cn/models/junkaX/ffpic-nic)**
([中文说明](https://www.modelscope.cn/models/junkaX/ffpic-nic/file/view/master/README_zh.md)):

| Model | Architecture | bpp | PSNR | SSIM | MS-SSIM | Params |
|:--|:--|--:|--:|--:|--:|--:|
| arch 2 grouped | grouped checkerboard hyperprior (ResNet + Swin) | **0.4854** | **33.17** | **0.9006** | 0.9771 | 10.2 M |
| arch 1 hyperprior | mean-scale hyperprior (Ballé 2018 baseline) | 0.5147 | 32.62 | 0.8962 | 0.9765 | 6.8 M |

DIV2K train, Kodak validation, 100k steps at λ = 0.0130.

```bash
# 1. fetch the weights (or: git clone https://www.modelscope.cn/junkaX/ffpic-nic.git)
pip install modelscope
modelscope download junkaX/ffpic-nic --local_dir nic-weights          # 213 MB, everything
modelscope download junkaX/ffpic-nic --local_dir nic-weights \
    --include "exported/*"                                            # 17.6 MB, C decode only

# 2. decode the sample stream that ships with them (from the repository root;
#    the binaries are in build/ after the Quick Start above)
NIC_MODEL=nic-weights/exported/arch2_grouped_decoder_int8.bin \
  ./build/picinfo nic-weights/exported/sample_kodim01.nic
```

The decoder looks for the model in `NIC_MODEL` first, then for a `.bin` beside the stream with
the same stem (`foo.nic` → `foo.bin`).  For a stream of your own, pass any `.bin` exported for
that model:

```bash
NIC_MODEL=path/to/arch2_grouped_decoder_int8.bin ./build/picinfo my_stream.nic
```

Encoding is not wired into the generic `file_encode()` path — a `.nic` needs a trained model
and a rate point.  Use the Python side:

```bash
cd python
python3 -m nic.codec encode ../nic-weights/arch2_grouped/grouped_n128_m192_lambda0.013.pth \
    kodim01.png kodim01.nic
```

See [`python/nic/README.md`](python/nic/README.md) for training, `python/nic/DESIGN.md` for the
format and the integer scale path, and `python/nic/export_decoder.py` (in the ModelScope repo)
to rebuild a `.bin` from a checkpoint.

#### Encoding Capability

Nine encoders ship:

- **BMP** (`BMP_encode`) — always writes a 32-bit uncompressed DIB (BI_RGB, bottom-up) with a 54-byte BITMAPINFOHEADER.
- **JPEG** (`JPG_encode`) — baseline sequential (SOF0), 8-bit, three components (YCbCr 4:2:0),
  standard JPEG Annex-K Huffman tables, quantized FDCT on 8×8 blocks, no restart markers.
- **PNG** (`PNG_encode`) — filter 0–4 adaptive (picks the row predictor with the smallest
  absolute-sum row delta), LZ77 + stored block or **fixed Huffman** deflate only (dynamic
  Huffman encoding is not implemented), colour type 2 (or 6 when some pixel is translucent),
  no interlace.
- **PNM** (`PNM_encode`, codec `pnm` or `ppm`) — binary PPM (P6, maxval 255) for an opaque picture,
  PAM (P7, `TUPLTYPE RGB_ALPHA`) when some pixel is translucent.
- **TGA** (`TGA_encode`) — true colour, bottom-up, 24-bit when every pixel is opaque and 32-bit
  with 8 alpha bits otherwise; RLE (type 10, packets kept within a row) when that is smaller,
  uncompressed (type 2) when not; with the TGA 2.0 footer.
- **TIFF** (`TIFF_encode`, codec `tiff` or `tif`) — little-endian baseline, 8-bit RGB (RGBA with
  unassociated alpha when some pixel is translucent), chunky, LZW (`lzw_encode_tiff` in
  `coding/lzw.c`) with the horizontal predictor, strips of about 8 KiB.

- **ICO** (`ICO_encode`) — one entry holding a PNG stream (Vista and later), full 8-bit alpha; at most
  256×256.
- **PSD** (`PSD_encode`) — version 1, 8-bit RGB, PackBits when smaller than raw.  An opaque picture
  is flat (composite only, empty colour mode, resource and layer sections).  A translucent one adds
  a fourth composite channel with straight alpha and one layer holding the same pixels with its
  transparency as channel −1; the layer count is written as −1, which per the spec marks the
  composite's first alpha channel as the merged transparency.  ffmpeg decodes these exactly;
  macOS ImageIO applies the alpha to the colours twice when it reads any PSD composite.
- **GIF** (`GIF_encode`) — a single image GIF89a.  Up to 256 colours (255 with transparency) are
  kept exactly; more are reduced by median cut over a 5:5:5 histogram and Floyd–Steinberg
  dithered.  Pixels with alpha below 128 become the transparent index, declared in a Graphic
  Control Extension.  LZW is `lzw_encode_gif` in `coding/lzw.c`.

All nine take whatever layout the decoder produced (`cs_to_bgra32` in `utils/colorspace.c`
converts it), and `test_encode` round trips each through our own decoders.  Invoke them
through the `transcode` helper:

```
./transcode --codec jpg   some_input.png     # -> some_input.png_transcode.JPG
./transcode --codec bmp   some_input.jpg     # -> some_input.jpg_transcode.BMP
./transcode --codec png   some_input.jpg     # -> some_input.jpg_transcode.PNG
./transcode --codec ppm   some_input.jpg     # -> some_input.jpg_transcode.PNM
./transcode --codec tga   some_input.png     # -> some_input.png_transcode.TGA
./transcode --codec tiff  some_input.png     # -> some_input.png_transcode.TIFF
./transcode --codec ico   icon_256.png       # -> icon_256.png_transcode.ICO
./transcode --codec psd   some_input.png     # -> some_input.png_transcode.PSD
./transcode --codec gif   some_input.png     # -> some_input.png_transcode.GIF
```

HEIF has a container writer but no HEVC encoder yet: `heif_write_still` in `format/heif_write.c`
wraps an Annex B HEVC intra picture into a HEIF file (`ftyp` `heic`/`heix`, `hvcC` built from the
VPS/SPS/PPS, `ispe` and `pixi` from the SPS after the conformance crop, an optional `nclx` `colr`,
the item in `mdat` with 4 byte NAL lengths).

There is no encoder for HEIF, AVIF, WEBP, EXR, JP2, or SVG — those are
decode-only in this tree.

#### Quick Start / Build

Prerequisites:

| Dependency                | Mandatory? | Where it comes from | Notes |
|:--------------------------|:----------:|:--------------------|:------|
| C11 compiler + CMake ≥ 3.11 |     Yes     | system toolchain    | |
| SDL 3 (headers + lib)     |     Yes     | System package **or** auto-fetched via FetchContent | CMake tries `find_package(SDL3 CONFIG QUIET)` first; if that misses it clones `libsdl-org/SDL` release-3.4.18 and builds a static copy automatically. |
| POSIX `xxd`               |  Optional   | system (usually from vim-common) | Required only for OpenCL / Vulkan backend: it embeds `.cl` and `.comp` files as C arrays at build time. |
| OpenCL runtime + headers  |  Optional   | system (e.g. `opencl-headers`, vendor ICD) | If found at configure time the OpenCL DCT backend is compiled in. |
| Vulkan SDK + `glslc`      |  Optional   | system (`vulkan-sdk`, `shaderc`) | If found, the Vulkan DCT backend is compiled in; `glslc` is required to compile the SPIR-V shader before `xxd` embeds it. |

The build compiles with `-march=native`.  On x86 with AVX2 that enables the SIMD kernels in
`arch/x86` (HEVC inverse transform, dequantisation and intra prediction, YUV→BGRA) and the
NIC convolutions in `coding/nic_*.c` (AVX2, plus AVX-VNNI where the compiler targets it).  The
HEVC kernels and the VNNI path are also gated at run time with `__builtin_cpu_supports`, and
every kernel is bit-exact with the scalar code it replaces.  `NIC_NO_SIMD=1` forces the scalar
NIC path for A/B checks.

Out-of-source build only — CMake aborts immediately if you run it from the repository root.

```bash
mkdir -p build && cd build

# minimal (SDL3 will be fetched automatically if missing)
cmake ..
make -j$(nproc)

# optional toggles
cmake -DFFPIC_ENABLE_SANITIZERS=ON  ..     # ASan + UBSan instrumentation
cmake -DBUILD_TESTING=ON             ..     # compile and register the ctest test suite
```

After build, the main binaries land in the build directory:

| Binary   | What it does | Invocation |
|:--------:|:------------:|:-----------|
| `picinfo` | Probes the format, prints all container/header metadata, optionally skips pixel decode | `./picinfo [--skip_decode \| -s] path/to/file` |
| `sdlshow` | Decodes one image and displays it in a SDL3 window — small images (<180×60) are centred inside a 480×360 canvas, larger images use their native dimensions; animations run to exhaustion | `./sdlshow path/to/file` |
| `transcode` | Decodes one image and re-encodes it through a named encoder (see Encoding Capability above) | `./transcode --codec <bmp\|jpg\|png\|ppm\|tga\|tiff\|ico\|psd\|gif> path/to/file` |

Run the unit test suite with ctest (only after `-DBUILD_TESTING=ON`; the registered suite is
23 tests, including `test_tile_map` — a math-only unit test for HEVC CT-address remapping that
does **not** link libffpic and therefore does not exercise the actual decode path):

```bash
cd build && ctest --output-on-failure
```

#### Testing with damaged input

A decoder that only ever sees valid files is half tested.  `tests/fuzz_decode.py` mutates every
sample (a few flipped bytes, sometimes a truncation) and runs `picinfo` on the result; refusing
the file is fine, but a crash, a sanitizer report or a hang fails the run.  Build with the
sanitizers so memory errors are caught, not just the crashes they happen to cause:

```bash
cmake -B san -DFFPIC_ENABLE_SANITIZERS=ON -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON .
cmake --build san -j
python3 tests/fuzz_decode.py --picinfo san/picinfo \
    --seeds tests/data tests/data/fuzz_seeds --iterations 4 --seed 1
```

The run is reproducible from `--seed`, and failing inputs are kept in `fuzz-failures/`.  Every
input that has found a bug lives in `tests/data/fuzz` (named after the bug) and is replayed by
`test_fuzz_regress` on each test run.  CI runs a short fixed-seed pass on every pull request;
`.github/workflows/fuzz.yml` runs a longer one with a fresh seed every night.
`tests/data/fuzz_seeds` (from `tests/gen_fuzz_seeds.py`) supplies PNG, BMP, TIFF, TGA, ICO, GIF,
EXR and SVG seeds for formats the decoder tests otherwise build inline.  Fixtures that need an
independent encoder have their own generators (`tests/gen_*_samples.py`), each writing the exact
bytes the decoder must produce next to the image.

#### Known Limitations

This is a teaching project, so gaps are documented in public rather than hidden:

**Container / format layer**

- HEIF and AVIF both support **animated tracks**: `moov`/`stbl` (stco/co64, stsz, stsc,
  stts) are parsed and the first track with an `hvc1`/`hev1` (HEIF) or `av01` (AVIF)
  sample entry is decoded frame-by-frame; per-frame timing comes from the `stts` sample delta
  field.  Limits: `edts` edit lists, `sdtp` sample dependency flags and multi-track grids
  are ignored, variable-frame-rate files have not been verified in practice, and **all
  animated sequences must be all-intra** — any P/B or AV1 inter frame returns `-ENOTSUP`
  from the decoder (`coding/av1.c:525` for AV1, HEVC P/B slices are never entered).
  Derived image items `grid`, `iden` and `iovl` are composed; every item payload must be
  present up-front in the file (no progressive download).
- **AVIF** / AV1 is intra-frame only: no inter-frame reference, no reference picture queue,
  no `ref_frame_mvs`-style motion information.  The AV1 sequence header is parsed faithfully
  but the decoder ignores every syntax element that touches inter prediction.
  Uniformly spaced multi-tile items (e.g. `avif_tiles.heic` in the test suite) are fully
  supported — the decoder splits `tile_group` payloads per `mi_row_starts[]` / `mi_col_starts[]`
  and reconstructs each SB-range independently — but **non-uniform** tile layouts are an
  explicit `-ENOTSUP` at `coding/av1.c:653` (range-decoder-driven tile width CDF is
  unimplemented).
  **OBU_METADATA** items of type `CLLI` (3) and `MDCV` (2) are parsed in the production
  decoder (`coding/av1.c:1312–1346`, metadata-type enum corrected to spec values in
  `format/avif.h:64–69`) and their numeric fields are forwarded through
  `avif_color_profile` → `cs_profile_set_hdr` to adjust the base brightness and Reinhard
  normalization of the PQ/HLG tone mapper.  No real-world sample ships a type-5 OBU, so the
  path is exercised only on hand-crafted bitstreams.
- **HEVC** is intra-frame only: only IDR slices (`IDR_W_RADL`, `IDR_N_LP`) are decoded; every
  other VCL NAL type, CRA and all-intra TRAIL pictures included, returns `-ENOTSUP`.  No
  inter-slice motion compensation, no lossless mode; SEI messages are parsed and discarded.  Motion-vector machinery
  (`sps_max_num_ref_pic_in_sps`, `inter_slice_flag`, etc.) is parsed from headers but never
  drives the reconstructor.  The CT-address remapping tables
  (`CtbAddrRsToTs`, `CtbAddrTsToRs`, `TileId`, `MinTbAddrZs`) are built correctly in
  `calc_pps_params`, exercised by `test_tile_map` (`tests/test_tile_map.c`), and have been run
  end-to-end on a real x265-encoded multi-tile bitstream in the CI suite
  (`tests/data/hevc_tiles_real.265`).  The in-loop **deblocking filter** and **SAO filter**
  are implemented and invoked in spec order (`deblock → SAO` inside `inloop_filter`).
  Simplifications: with no inter slice the boundary strength is always derived as B_S = 2,
  chroma filtering uses the 3-tap weak path only, and the cross-slice boundary condition (spec
  `SlcAddrRs` comparison) is still a FIXME; loop filtering across tile and PCM boundaries is
  correctly gated.
- **WEBP**: VP8L images that use meta Huffman codes are refused, and animated WebP
  (`ANIM`/`ANMF`) is not decoded.
- **JPEG** decoding upsamples chroma by replication, so colour edges are a little softer than
  in libjpeg's output (about 0.9 more mean error on a 4:2:0 test picture).
- **JP2**, **PSD**, **EXR**, **BPG**, and **SVG** are only partially supported; see the format
  table for the exact scope of each.

**Scope — intentionally out of range**

- Inter-frame prediction is out of scope for both codecs that support it natively:
  HEVC P/B slices and AV1 inter frames (including inter-frames inside animated AVIF tracks)
  hit an explicit `-ENOTSUP` return path.  A still single frame is always intra by
  definition and is unaffected.

**Encoding**

- BMP, baseline sequential JPEG and PNG (filter-adaptive, fixed-Huffman deflate) are
  implemented — see the Encoding Capability section above.
- The JPEG encoder is 8-bit YCbCr 4:2:0 only, no restart markers, no progressive, no
  arithmetic coding.  The PNG encoder ships without dynamic Huffman trees, which makes
  large uniform-colour blocks ~10× larger than `libpng` output in the worst case.

If any of the above is on your to-do list, the relevant source file is usually the only place
you need to change.
