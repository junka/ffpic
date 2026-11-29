/* Encoder round trips: BMP, PNG, JPEG, PNM/PAM, TGA, TIFF, ICO, PSD and GIF.
 *
 * A smooth test picture is handed to each encoder in several of the layouts
 * decoders produce (B,G,R,A bytes with a padded pitch, packed BGR24, 16 bit
 * BGRA64), written to disk, decoded again with our own decoder and compared
 * through cs_to_bgra32.  The lossless ones must come back exact; JPEG, and
 * GIF beyond 256 colours, must stay close.  GIF alpha is one bit.  The size is odd on purpose: 4:2:0 JPEG MCUs are
 * 16x16 and BMP rows are padded, so edges and padding are both exercised. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "colorspace.h"
#include "file.h"
#include "lzw.h"

/* the picture size; a blocky picture (flat 8x4 tiles) gives TGA's RLE
 * runs to find, and a large one spreads TIFF over many strips and takes
 * LZW through every code width and past a clear code */
static int W = 37, H = 21, blocky;
/* translucent pixels, checked on the way back by the decoders that keep
 * alpha (PNG, PAM, ICO, PSD) */
static int alpha;

static uint8_t
test_alpha(int x, int y)
{
    return alpha ? (uint8_t)((x * 7 + y * 11) & 0xFF) : 0xFF;
}

static void
test_rgb(int x, int y, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (blocky) {
        x &= ~7;
        y &= ~3;
    }
    *r = (uint8_t)(40 + 5 * x);
    *g = (uint8_t)(220 - 8 * y);
    *b = (uint8_t)(60 + 2 * x + 3 * y);
}

/* the same picture in one of three source layouts */
static void *
make_pixels(uint32_t format, int *pitch)
{
    int bpp = format == CS_PIXELFORMAT_BGR24 ? 3 :
              format == CS_PIXELFORMAT_BGRA64 ? 8 : 4;
    *pitch = W * bpp + 12;                  /* padded, like decoders do */
    uint8_t *px = calloc((size_t)*pitch, H);
    for (int y = 0; px && y < H; y++) {
        for (int x = 0; x < W; x++) {
            uint8_t r, g, b;
            test_rgb(x, y, &r, &g, &b);
            uint8_t *d = px + (size_t)y * *pitch + (size_t)x * bpp;
            if (bpp == 8) {
                uint16_t s[4] = {(uint16_t)(b * 257), (uint16_t)(g * 257),
                                 (uint16_t)(r * 257),
                                 (uint16_t)(test_alpha(x, y) * 257)};
                memcpy(d, s, sizeof(s));
            } else {
                d[0] = b;
                d[1] = g;
                d[2] = r;
                if (bpp == 4) {
                    d[3] = test_alpha(x, y);
                }
            }
        }
    }
    return px;
}

static int
round_trip(const char *codec, uint32_t format, const char *fmt_name,
           int max_err, double max_mean)
{
    char path[64];
    int pitch, rc = 0;
    struct file_ops *enc = file_find_codec(codec);
    struct pic src;

    memset(&src, 0, sizeof(src));
    src.width = W;
    src.height = H;
    src.format = (int)format;
    src.depth = format == CS_PIXELFORMAT_BGR24 ? 24 :
                format == CS_PIXELFORMAT_BGRA64 ? 64 : 32;
    src.pixels = make_pixels(format, &pitch);
    src.pitch = pitch;
    if (!enc || !enc->encode || !src.pixels) {
        printf("%s: no encoder\n", codec);
        free(src.pixels);
        return -1;
    }
    snprintf(path, sizeof(path), "encode_rt_%s_%s_%dx%d%s", fmt_name, codec,
             W, H, blocky ? "_blocky" : alpha ? "_alpha" : "");
    file_encode(enc, &src, path);
    free(src.pixels);

    struct file_ops *dec = file_probe(path);
    struct pic *p = dec ? file_load(dec, path, 0) : NULL;
    uint8_t *bgra = p ? cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                     p->format) : NULL;
    if (!bgra || p->width != W || p->height != H) {
        printf("%s from %s %dx%d%s: did not decode back\n", codec, fmt_name,
               W, H, blocky ? " blocky" : alpha ? " alpha" : "");
        rc = -1;
    } else {
        int worst = 0;
        long sum = 0;
        int binary = !strcmp(codec, "GIF");    /* transparent or opaque */
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                uint8_t want[4];
                test_rgb(x, y, &want[2], &want[1], &want[0]);
                const uint8_t *got = bgra + ((size_t)y * W + x) * 4;
                want[3] = test_alpha(x, y);
                if (binary) {
                    want[3] = want[3] >= 128 ? 255 : 0;
                }
                /* a transparent GIF pixel has no colour to compare */
                for (int c = (binary && !want[3]) ? 3 : 0; c < (alpha ? 4 : 3); c++) {
                    int d = abs(got[c] - want[c]);
                    sum += d;
                    worst = d > worst ? d : worst;
                }
            }
        }
        double mean = (double)sum / (W * H * 3);
        if (worst > max_err || mean > max_mean) {
            printf("%s from %s %dx%d%s: max error %d (allowed %d), mean %.2f (%.2f)\n",
                   codec, fmt_name, W, H, blocky ? " blocky" : alpha ? " alpha" : "", worst,
                   max_err, mean, max_mean);
            rc = -1;
        } else {
            printf("%s from %s %dx%d%s: ok, max error %d, mean %.2f\n", codec,
                   fmt_name, W, H, blocky ? " blocky" : alpha ? " alpha" : "", worst, mean);
        }
    }
    free(bgra);
    if (p) {
        file_free(dec, p);
    }
    remove(path);
    return rc;
}

static int
file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) {
        fclose(f);
    }
    return f != NULL;
}

/* encode a w x h B,G,R,A picture with codec into path; pixels may be NULL
 * when the encoder is expected to refuse the size before reading them */
static void
encode_bgra(const char *codec, uint8_t *pixels, int w, int h, int format,
            const char *path)
{
    struct pic src;
    memset(&src, 0, sizeof(src));
    src.width = w;
    src.height = h;
    src.format = format;
    src.depth = 32;
    src.pitch = w * 4;
    src.pixels = pixels;
    file_encode(file_find_codec(codec), &src, path);
}

/* decode path and return tight B,G,R,A, or NULL */
static uint8_t *
decode_bgra(const char *path, int w, int h)
{
    struct file_ops *dec = file_probe(path);
    struct pic *p = dec ? file_load(dec, path, 0) : NULL;
    uint8_t *bgra = p && p->width == w && p->height == h ?
        cs_to_bgra32(p->pixels, p->width, p->height, p->pitch, p->format) :
        NULL;
    if (p) {
        file_free(dec, p);
    }
    return bgra;
}

static uint32_t
le32(const uint8_t *b)
{
    return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

/* Write "old" to path; return whether path still holds exactly that. */
static void
put_old(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs("old", f);
        fclose(f);
    }
}

static int
still_old(const char *path)
{
    FILE *f = fopen(path, "rb");
    char old[8] = {0};
    int kept = f && fread(old, 1, sizeof(old), f) == 3 && !strcmp(old, "old");
    if (f) {
        fclose(f);
    }
    return kept;
}

/* Sizes a format cannot hold, and a pixel format no encoder can read, are
 * refused without leaving a file behind, and an existing file of that name
 * keeps its contents: file_encode() only replaces it once the encoder has
 * succeeded. */
static int
encoder_refusals(void)
{
    int failed = 0;
    const char *path = "encode_refused.out";
    static const struct {
        const char *codec;
        int w, h;
    } big[] = {
        {"JPG", 70000, 1},          /* SOF holds 16 bit dimensions */
        {"JPG", 1, 70000},
        {"GIF", 65535, 65535},      /* fits the header, not the LZW buffer */
        {"BMP", 40000, 40000},      /* over 4 GB */
        {"TGA", 70000, 1},
        {"ICO", 257, 1},
        {"PSD", 30001, 1},
    };
    remove(path);
    for (size_t i = 0; i < sizeof(big) / sizeof(big[0]); i++) {
        /* one real row that every row aliases (pitch 0): the size has to
         * be refused before file_encode() converts the whole picture */
        struct pic src;
        memset(&src, 0, sizeof(src));
        src.width = big[i].w;
        src.height = big[i].h;
        src.depth = 32;
        src.format = CS_PIXELFORMAT_BGRA_BYTES;
        src.pixels = calloc((size_t)big[i].w, 4);
        struct file_ops *enc = file_find_codec(big[i].codec);
        int rc = file_encode(enc, &src, path);
        int wrote = file_exists(path);
        remove(path);
        put_old(path);
        rc |= file_encode(enc, &src, path);
        free(src.pixels);
        if (rc >= 0) {
            printf("%s %dx%d: file_encode did not report the refusal\n",
                   big[i].codec, big[i].w, big[i].h);
            failed++;
        }
        if (wrote) {
            printf("%s %dx%d: wrote a file instead of refusing\n",
                   big[i].codec, big[i].w, big[i].h);
            failed++;
        } else if (!still_old(path)) {
            printf("%s %dx%d: refused but clobbered the existing file\n",
                   big[i].codec, big[i].w, big[i].h);
            failed++;
        } else {
            printf("%s %dx%d: refused\n", big[i].codec, big[i].w, big[i].h);
        }
        remove(path);
    }
    static const char *codecs[] = {"BMP", "PNG", "PNM", "TGA", "TIFF", "ICO",
                                   "PSD", "GIF", "JPG"};
    uint8_t px[4 * 4] = {0};
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
        put_old(path);
        encode_bgra(codecs[i], px, 2, 2, 0x7FFFFFFF, path);
        if (!still_old(path)) {
            printf("%s, unknown pixel format: clobbered the existing file\n",
                   codecs[i]);
            failed++;
        } else {
            printf("%s, unknown pixel format: refused\n", codecs[i]);
        }
        remove(path);
    }
    return failed;
}

/* BMP declares 72 dpi (2835 pixels per metre) */
static int
bmp_resolution(void)
{
    const char *path = "encode_bmp_dpi.bmp";
    uint8_t px[4 * 4] = {0}, hdr[54];
    encode_bgra("BMP", px, 2, 2, CS_PIXELFORMAT_BGRA_BYTES, path);
    FILE *f = fopen(path, "rb");
    int ok = f && fread(hdr, sizeof(hdr), 1, f) == 1 &&
             le32(hdr + 38) == 2835 && le32(hdr + 42) == 2835;
    if (f) {
        fclose(f);
    }
    remove(path);
    printf("BMP resolution: %s\n", ok ? "ok, 2835 px/m" : "wrong");
    return !ok;
}

/* Every TIFF strip of odd length is followed by a zero pad byte, not by
 * whatever the output buffer held there. */
static int
tiff_strip_padding(void)
{
    const char *path = "encode_tiff_pad.tif";
    int w = 301, h = 397, failed = 0, odd = 0;
    uint8_t *px = malloc((size_t)w * h * 4);
    uint32_t seed = 12345;
    for (size_t i = 0; px && i < (size_t)w * h * 4; i++) {
        seed = seed * 1103515245 + 12345;
        px[i] = (i & 3) == 3 ? 0xFF : (uint8_t)((seed >> 16) & 0x0F);
    }
    encode_bgra("TIFF", px, w, h, CS_PIXELFORMAT_BGRA_BYTES, path);
    free(px);
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long len = 0;
    if (f && fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) > 8 &&
        fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)len)) &&
        fread(b, (size_t)len, 1, f) == 1) {
        uint32_t ifd = le32(b + 4), n = b[ifd] | b[ifd + 1] << 8;
        uint32_t offs = 0, cnts = 0, nstrips = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *e = b + ifd + 2 + 12 * i;
            int tag = e[0] | e[1] << 8;
            if (tag == 273 || tag == 279) {
                nstrips = le32(e + 4);
                uint32_t at = nstrips > 1 ? le32(e + 8) : (uint32_t)(e + 8 - b);
                if (tag == 273) {
                    offs = at;
                } else {
                    cnts = at;
                }
            }
        }
        for (uint32_t s = 0; offs && cnts && s < nstrips; s++) {
            uint32_t o = le32(b + offs + 4 * s), c = le32(b + cnts + 4 * s);
            if (c & 1) {
                odd++;
                if (o + c >= (uint32_t)len || b[o + c] != 0) {
                    failed++;
                }
            }
        }
    } else {
        failed++;
    }
    if (f) {
        fclose(f);
    }
    free(b);
    remove(path);
    printf("TIFF strip padding: %s (%d odd strips)\n", failed ? "wrong" : "ok",
           odd);
    return failed;
}

/* Noise does not compress: PNG falls back to stored blocks, which must
 * fit the output buffer sized for exactly that worst case. */
static int
png_incompressible(void)
{
    const char *path = "encode_png_noise.png";
    int w = 300, h = 257, failed = 0;
    size_t n = (size_t)w * h * 4;
    uint8_t *px = malloc(n);
    uint32_t seed = 99;
    for (size_t i = 0; px && i < n; i++) {
        seed = seed * 1103515245 + 12345;
        px[i] = (uint8_t)(seed >> 16);
    }
    encode_bgra("PNG", px, w, h, CS_PIXELFORMAT_BGRA_BYTES, path);
    uint8_t *got = decode_bgra(path, w, h);
    failed = !px || !got || memcmp(px, got, n) != 0;
    printf("PNG noise %dx%d: %s\n", w, h, failed ? "did not round trip" : "ok");
    free(px);
    free(got);
    remove(path);
    return failed;
}

/* More than 2^32 / 255 pixels in one 5:5:5 cell: the median cut sums of
 * a near white picture used to wrap and turn it almost black. */
static int
gif_large_cell(void)
{
    const char *path = "encode_gif_white.gif";
    int w = 4200, h = 4100, failed = 0;
    size_t npx = (size_t)w * h;
    uint8_t *px = malloc(npx * 4);
    for (int y = 0; px && y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *d = px + ((size_t)y * w + x) * 4;
            /* 512 colours, all of them 248..255: one cell */
            d[0] = (uint8_t)(248 + ((x / 8 + y / 8) & 7));
            d[1] = (uint8_t)(248 + (y & 7));
            d[2] = (uint8_t)(248 + (x & 7));
            d[3] = 0xFF;
        }
    }
    encode_bgra("GIF", px, w, h, CS_PIXELFORMAT_BGRA_BYTES, path);
    free(px);
    uint8_t *got = decode_bgra(path, w, h);
    int lowest = 255;
    for (size_t i = 0; got && i < npx * 4; i++) {
        if ((i & 3) != 3 && got[i] < lowest) {
            lowest = got[i];
        }
    }
    failed = !got || lowest < 240;
    printf("GIF %dx%d near white: %s, darkest sample %d\n", w, h,
           failed ? "wrong" : "ok", lowest);
    free(got);
    remove(path);
    return failed;
}

/* TIFF LZW straight through lzw_encode_tiff and back: empty, one byte,
 * and 300 KB mixing runs with noise, which passes 4094 codes many times */
static int
lzw_round_trip(void)
{
    enum { N = 300000 };
    uint8_t *in = malloc(N), *z = malloc(N * 3 / 2 + 16), *back = malloc(N);
    int failed = 0;
    uint32_t seed = 12345;
    for (int i = 0; in && i < N; i++) {
        seed = seed * 1103515245u + 12345u;
        in[i] = (i / 1000) % 3 == 0 ? (uint8_t)(seed >> 24) : (uint8_t)(i / 7);
    }
    static const int lens[] = {0, 1, 2, 4093, 70000, N};
    for (size_t k = 0; in && z && back && k < sizeof(lens) / sizeof(lens[0]); k++) {
        int n = lens[k];
        int zl = lzw_encode_tiff(in, n, z, N * 3 / 2 + 16);
        int got = zl < 0 ? -1 : lzw_decode_tiff(0, 8, z, zl, back, N);
        if (got != n || memcmp(in, back, (size_t)n)) {
            printf("lzw %d bytes: encoded %d, decoded %d\n", n, zl, got);
            failed++;
        } else {
            printf("lzw %d bytes: ok, %d compressed\n", n, zl);
        }
    }
    /* GIF LZW at every code size, indices masked to fit it */
    for (int cs = 2; in && z && back && cs <= 8; cs++) {
        int n = cs == 8 ? N : 70000;
        uint8_t *m = malloc((size_t)n);
        for (int i = 0; m && i < n; i++) {
            m[i] = in[i] & ((1 << cs) - 1);
        }
        int zl = m ? lzw_encode_gif(cs, m, n, z, N * 3 / 2 + 16) : -1;
        int got = zl < 0 ? -1 : lzw_decode_gif(1, cs, z, zl, back, N);
        if (got != n || memcmp(m, back, (size_t)n)) {
            printf("gif lzw code size %d, %d bytes: encoded %d, decoded %d\n",
                   cs, n, zl, got);
            failed++;
        } else {
            printf("gif lzw code size %d, %d bytes: ok, %d compressed\n", cs,
                   n, zl);
        }
        free(m);
    }
    free(in);
    free(z);
    free(back);
    return failed;
}

int
main(void)
{
    static const struct {
        uint32_t format;
        const char *name;
    } layouts[] = {
        {CS_PIXELFORMAT_BGRA_BYTES, "bgra"},
        {CS_PIXELFORMAT_BGR24, "bgr24"},
        {CS_PIXELFORMAT_BGRA64, "bgra64"},
    };
    int failed = lzw_round_trip();

    file_ops_init();
    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        failed += round_trip("BMP", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("PNG", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("PNM", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("TGA", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("TIFF", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("ICO", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("PSD", layouts[i].format, layouts[i].name, 0, 0) != 0;
        /* 777 colours: median cut to 256 and dithering */
        failed += round_trip("GIF", layouts[i].format, layouts[i].name, 24, 3.0) != 0;
        /* The encoder uses the Annex K tables (quality 50).  Measured on
         * this picture: Pillow's quality 50 encode decoded by Pillow is off
         * by max 15 / mean 2.81, ours by 13 / 2.87; decoding either with
         * our decoder (plain chroma upsampling) adds about 0.9 to the mean. */
        failed += round_trip("JPG", layouts[i].format, layouts[i].name, 20, 4.5) != 0;
    }
    /* translucent: PAM instead of PPM, an RGBA PNG inside the ICO, a
     * fourth PSD channel */
    alpha = 1;
    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        if (layouts[i].format == CS_PIXELFORMAT_BGR24) {
            continue;
        }
        failed += round_trip("PNG", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("PNM", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("ICO", layouts[i].format, layouts[i].name, 0, 0) != 0;
        failed += round_trip("PSD", layouts[i].format, layouts[i].name, 0, 0) != 0;
    }
    /* a blocky translucent picture is 30 colours plus the transparent slot */
    blocky = 1;
    failed += round_trip("GIF", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("GIF", CS_PIXELFORMAT_BGRA64, "bgra64", 0, 0) != 0;
    blocky = 0;
    alpha = 0;
    /* TGA picks RLE for the blocky picture; the large one is 45 TIFF strips */
    blocky = 1;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("TIFF", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("PSD", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("GIF", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("GIF", CS_PIXELFORMAT_BGR24, "bgr24", 0, 0) != 0;
    W = 256;    /* the largest icon, stored as 0 in the directory */
    H = 256;
    failed += round_trip("ICO", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    W = 301;
    H = 397;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    blocky = 0;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGR24, "bgr24", 0, 0) != 0;
    failed += round_trip("TIFF", CS_PIXELFORMAT_BGR24, "bgr24", 0, 0) != 0;
    /* enough pixels for LZW clear codes, and colours wrapping past 255 into
     * all 65536 combinations of the test picture.  Measured: ours max 62,
     * mean 12.24; ffmpeg's palettegen + paletteuse (Floyd-Steinberg) max 96,
     * mean 13.00 on the same picture. */
    failed += round_trip("GIF", CS_PIXELFORMAT_BGR24, "bgr24", 70, 13.0) != 0;
    failed += encoder_refusals();
    failed += bmp_resolution();
    failed += tiff_strip_padding();
    failed += png_incompressible();
    failed += gif_large_cell();
    file_ops_deinit();
    return failed ? 1 : 0;
}
