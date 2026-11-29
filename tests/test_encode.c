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
    enc->encode(&src, path);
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
    file_ops_deinit();
    return failed ? 1 : 0;
}
