/* Encoder round trips: BMP, PNG, JPEG, PNM, TGA and TIFF.
 *
 * A smooth test picture is handed to each encoder in several of the layouts
 * decoders produce (B,G,R,A bytes with a padded pitch, packed BGR24, 16 bit
 * BGRA64), written to disk, decoded again with our own decoder and compared
 * through cs_to_bgra32.  BMP, PNG, PNM, TGA and TIFF are lossless and must come back exact;
 * JPEG must stay close.  The size is odd on purpose: 4:2:0 JPEG MCUs are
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
                                 (uint16_t)(r * 257), 0xFFFF};
                memcpy(d, s, sizeof(s));
            } else {
                d[0] = b;
                d[1] = g;
                d[2] = r;
                if (bpp == 4) {
                    d[3] = 0xFF;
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
             W, H, blocky ? "_blocky" : "");
    enc->encode(&src, path);
    free(src.pixels);

    struct file_ops *dec = file_probe(path);
    struct pic *p = dec ? file_load(dec, path, 0) : NULL;
    uint8_t *bgra = p ? cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                     p->format) : NULL;
    if (!bgra || p->width != W || p->height != H) {
        printf("%s from %s %dx%d%s: did not decode back\n", codec, fmt_name,
               W, H, blocky ? " blocky" : "");
        rc = -1;
    } else {
        int worst = 0;
        long sum = 0;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                uint8_t want[3];
                test_rgb(x, y, &want[2], &want[1], &want[0]);
                const uint8_t *got = bgra + ((size_t)y * W + x) * 4;
                for (int c = 0; c < 3; c++) {
                    int d = abs(got[c] - want[c]);
                    sum += d;
                    worst = d > worst ? d : worst;
                }
            }
        }
        double mean = (double)sum / (W * H * 3);
        if (worst > max_err || mean > max_mean) {
            printf("%s from %s %dx%d%s: max error %d (allowed %d), mean %.2f (%.2f)\n",
                   codec, fmt_name, W, H, blocky ? " blocky" : "", worst,
                   max_err, mean, max_mean);
            rc = -1;
        } else {
            printf("%s from %s %dx%d%s: ok, max error %d, mean %.2f\n", codec,
                   fmt_name, W, H, blocky ? " blocky" : "", worst, mean);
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
        /* The encoder uses the Annex K tables (quality 50).  Measured on
         * this picture: Pillow's quality 50 encode decoded by Pillow is off
         * by max 15 / mean 2.81, ours by 13 / 2.87; decoding either with
         * our decoder (plain chroma upsampling) adds about 0.9 to the mean. */
        failed += round_trip("JPG", layouts[i].format, layouts[i].name, 20, 4.5) != 0;
    }
    /* TGA picks RLE for the blocky picture; the large one is 45 TIFF strips */
    blocky = 1;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    failed += round_trip("TIFF", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    W = 301;
    H = 397;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGRA_BYTES, "bgra", 0, 0) != 0;
    blocky = 0;
    failed += round_trip("TGA", CS_PIXELFORMAT_BGR24, "bgr24", 0, 0) != 0;
    failed += round_trip("TIFF", CS_PIXELFORMAT_BGR24, "bgr24", 0, 0) != 0;
    file_ops_deinit();
    return failed ? 1 : 0;
}
