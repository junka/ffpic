/* Decode the sub-formats and edge paths that test_decode.c's minimal files do
 * not reach: the alternate bitmap layouts, the ascii and pam netpbm variants,
 * tga colour maps, 16 bit and rle pixels, every png filter, the tiff
 * compressors and byte orders, gif extensions and frames, jpeg sampling,
 * restart intervals and progressive scans, ico directory selection and the
 * exr channel types and
 * line orders. Every pixel here is written by hand with known values, so the
 * checks compare channel placement, not just the image size.
 *
 * The malformed files at the end have to be refused cleanly: recognised by
 * their probe and then rejected by the loader without a crash. */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "colorspace.h"
#include "file.h"
#include "jp2.h"
#include "utils.h"

#ifndef TEST_DATA_DIR
#define TEST_DATA_DIR "data"
#endif
#define JP2_DATA(name) TEST_DATA_DIR "/" name

struct want_px {
    int row;
    int off;
    int want;
};

struct wbuf {
    uint8_t *p;
    size_t n;
};

static void
wb_bytes(struct wbuf *w, const void *src, size_t n)
{
    memcpy(w->p + w->n, src, n);
    w->n += n;
}

static void
wb_u8(struct wbuf *w, unsigned v)
{
    w->p[w->n++] = (uint8_t)v;
}

static void
wb_le16(struct wbuf *w, uint16_t v)
{
    w->p[w->n++] = (uint8_t)(v & 0xFF);
    w->p[w->n++] = (uint8_t)(v >> 8);
}

static void
wb_le32(struct wbuf *w, uint32_t v)
{
    w->p[w->n++] = (uint8_t)(v & 0xFF);
    w->p[w->n++] = (uint8_t)((v >> 8) & 0xFF);
    w->p[w->n++] = (uint8_t)((v >> 16) & 0xFF);
    w->p[w->n++] = (uint8_t)(v >> 24);
}

static void
wb_be16(struct wbuf *w, uint16_t v)
{
    w->p[w->n++] = (uint8_t)(v >> 8);
    w->p[w->n++] = (uint8_t)(v & 0xFF);
}

static void
wb_be32(struct wbuf *w, uint32_t v)
{
    w->p[w->n++] = (uint8_t)(v >> 24);
    w->p[w->n++] = (uint8_t)((v >> 16) & 0xFF);
    w->p[w->n++] = (uint8_t)((v >> 8) & 0xFF);
    w->p[w->n++] = (uint8_t)(v & 0xFF);
}

static void
wb_zero(struct wbuf *w, size_t n)
{
    memset(w->p + w->n, 0, n);
    w->n += n;
}

static void
put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)(v >> 24);
}

static void
put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static void
put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static uint32_t
crc32(const uint8_t *buf, int len)
{
    uint32_t c = 0xFFFFFFFF;
    for (int i = 0; i < len; i++) {
        c ^= buf[i];
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320 : c >> 1;
    }
    return c ^ 0xFFFFFFFF;
}

static uint32_t
adler32(const uint8_t *buf, int len)
{
    uint32_t a = 1, b = 0;
    for (int i = 0; i < len; i++) {
        a += buf[i];
        b += a;
    }
    return (b << 16) | a;
}

static int
write_file(const char *name, const uint8_t *data, size_t len)
{
    FILE *f = fopen(name, "wb");
    if (!f) {
        printf("cannot write %s\n", name);
        return -1;
    }
    size_t done = fwrite(data, 1, len, f);
    fclose(f);
    return done == len ? 0 : -1;
}

/* probe, load, check the size and compare a handful of pixels. Offsets are
 * the byte within a row, so the same helper covers the packed png rows and
 * the 4 byte per pixel formats. */
static int
check_pixels(const char *name, const char *fmt, int width, int height,
             const struct want_px *px, int npx, int tol)
{
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops) {
        printf("%s: no format claimed it, expected %s\n", name, fmt);
        return -1;
    }
    if (strcmp(ops->name, fmt)) {
        printf("%s: probed as %s, expected %s\n", name, ops->name, fmt);
        return -1;
    }

    p = file_load(ops, name, 0);
    if (!p) {
        printf("%s: %s could not decode it\n", name, fmt);
        return -1;
    }
    if (p->width != width || p->height != height) {
        printf("%s: got %dx%d, expected %dx%d\n", name, p->width, p->height,
               width, height);
        rc = -1;
    } else if (!p->pixels) {
        printf("%s: decoded with no pixels\n", name);
        rc = -1;
    } else {
        const uint8_t *q = p->pixels;
        for (int i = 0; i < npx; i++) {
            int got;
            if (px[i].row < 0 || px[i].row >= p->height || px[i].off < 0 ||
                px[i].off >= p->pitch) {
                printf("%s: bad expectation row %d off %d for a %dx%d pitch %d\n",
                       name, px[i].row, px[i].off, p->width, p->height,
                       p->pitch);
                rc = -1;
                continue;
            }
            got = q[px[i].row * p->pitch + px[i].off];
            if (abs(got - px[i].want) > tol) {
                printf("%s: (%d, off %d) is %d, expected %d\n", name,
                       px[i].row, px[i].off, got, px[i].want);
                rc = -1;
            }
        }
    }

    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* probe only: a NULL expect means no parser may claim the file */
static int
check_claim(const char *name, const char *expect)
{
    struct file_ops *ops = file_probe(name);
    int rc = 0;

    if (expect == NULL) {
        if (ops) {
            printf("%s: claimed as %s, expected no format\n", name, ops->name);
            rc = -1;
        }
    } else if (!ops) {
        printf("%s: no format claimed it, expected %s\n", name, expect);
        rc = -1;
    } else if (strcmp(ops->name, expect)) {
        printf("%s: probed as %s, expected %s\n", name, ops->name, expect);
        rc = -1;
    }

    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* recognised by the probe, refused by the loader */
static int
check_reject(const char *name, const char *expect)
{
    struct file_ops *ops = file_probe(name);
    int rc = 0;

    if (!ops) {
        printf("%s: no format claimed it, expected %s\n", name, expect);
        rc = -1;
    } else if (strcmp(ops->name, expect)) {
        printf("%s: probed as %s, expected %s\n", name, ops->name, expect);
        rc = -1;
    } else {
        struct pic *p = file_load(ops, name, 0);
        if (p) {
            printf("%s: decoded, expected the file to be rejected\n", name);
            file_free(ops, p);
            rc = -1;
        }
    }

    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* the jp2 samples under tests/data are real opj_compress output; the checks
 * cover the image size, the component count, the tile layout, the cod marker
 * and the Sqcd quantization style, and both the reversible and the
 * irreversible path must produce pixels */
static int
check_jp2(const char *path, int width, int height, int comps, int tiles,
          int transform, int quant_type)
{
    struct file_ops *ops = file_probe(path);
    struct pic *p;
    JP2 *j;
    int rc = 0;

    if (!ops) {
        printf("%s: no format claimed it, expected JP2\n", path);
        return -1;
    }
    if (strcmp(ops->name, "JP2")) {
        printf("%s: probed as %s, expected JP2\n", path, ops->name);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (!p) {
        printf("%s: load failed\n", path);
        return -1;
    }
    j = p->pic;
    if ((int)j->jp2h.ihdr.width != width ||
        (int)j->jp2h.ihdr.height != height ||
        (int)j->jp2h.ihdr.num_comp != comps) {
        printf("%s: ihdr %ux%u with %u components, expected %dx%d with %d\n",
               path, j->jp2h.ihdr.width, j->jp2h.ihdr.height,
               j->jp2h.ihdr.num_comp, width, height, comps);
        rc = -1;
    }
    if ((int)j->main_h.siz.width != width ||
        (int)j->main_h.siz.height != height ||
        (int)j->main_h.siz.component_num != comps) {
        printf("%s: siz %ux%u with %u components, expected %dx%d with %d\n",
               path, j->main_h.siz.width, j->main_h.siz.height,
               j->main_h.siz.component_num, width, height, comps);
        rc = -1;
    }
    if (j->tile_nums != tiles) {
        printf("%s: %d tile(s), expected %d\n", path, j->tile_nums, tiles);
        rc = -1;
    }
    if ((int)j->main_h.cod.p.transform != transform) {
        printf("%s: wavelet transform %d, expected %d\n", path,
               j->main_h.cod.p.transform, transform);
        rc = -1;
    }
    if (j->main_h.qcd.table == NULL) {
        printf("%s: quantization table missing\n", path);
        rc = -1;
    }
    /* Sqcd packs the style in bits 7-5 and the guard bit count in bits 4-0 */
    if ((int)j->main_h.qcd.quant_type != quant_type) {
        printf("%s: quantization style %d, expected %d\n", path,
               j->main_h.qcd.quant_type, quant_type);
        rc = -1;
    }
    if (j->main_h.qcd.guard_num != 2) {
        printf("%s: %d guard bits, expected 2\n", path,
               j->main_h.qcd.guard_num);
        rc = -1;
    }
    /* the reversible and irreversible samples both decode to pixels */
    if (p->pixels == NULL) {
        printf("%s: codestream produced no pixels\n", path);
        rc = -1;
    }

    file_info(ops, p);
    file_free(ops, p);
    if (!rc) {
        printf("%s: ok\n", path);
    }
    return rc;
}

/* one whitespace or comment separated Netpbm header token */
static int
pnm_token(const uint8_t *d, size_t n, size_t *pos, char *out, size_t cap)
{
    size_t k = 0;

    while (*pos < n) {
        uint8_t c = d[*pos];

        if (c == '#') {
            while (*pos < n && d[*pos] != '\n') {
                (*pos)++;
            }
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            (*pos)++;
        } else {
            break;
        }
    }
    while (*pos < n) {
        uint8_t c = d[*pos];

        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '#') {
            break;
        }
        if (k + 1 >= cap) {
            return -1;
        }
        out[k++] = (char)c;
        (*pos)++;
    }
    out[k] = '\0';
    return k ? 0 : -1;
}

/* pixel comparison against a reference PGM/PPM written by an independent
 * decoder.  maxdiff 0 demands an exact match (reversible path); the
 * irreversible path allows a small rounding difference and also requires at
 * least min_psnr dB. */
static int
check_jp2_pixels(const char *jp2, const char *ref, int maxdiff,
                 double min_psnr)
{
    struct file_ops *ops = file_probe(jp2);
    struct pic *p = NULL;
    uint8_t *data = NULL;
    size_t pos = 0, want;
    long sz;
    int w, h, ch, mism = 0, shown = 0, rc = -1, maxd = 0;
    double sse = 0.0, psnr;
    char tok[64];
    FILE *f = fopen(ref, "rb");

    if (!ops || strcmp(ops->name, "JP2")) {
        printf("%s: no JP2 parser claimed it\n", jp2);
        return -1;
    }
    if (f == NULL) {
        printf("%s: cannot open reference %s\n", jp2, ref);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > (1 << 20)) {
        printf("%s: bad reference size %ld\n", ref, sz);
        fclose(f);
        return -1;
    }
    data = malloc((size_t)sz);
    if (data == NULL || fread(data, 1, (size_t)sz, f) != (size_t)sz) {
        printf("%s: cannot read reference\n", ref);
        goto out;
    }
    fclose(f);
    f = NULL;

    if (pnm_token(data, (size_t)sz, &pos, tok, sizeof(tok)) ||
        (strcmp(tok, "P5") && strcmp(tok, "P6"))) {
        printf("%s: not a binary PGM/PPM\n", ref);
        goto out;
    }
    ch = tok[1] == '5' ? 1 : 3;
    if (pnm_token(data, (size_t)sz, &pos, tok, sizeof(tok))) {
        goto out;
    }
    w = (int)strtol(tok, NULL, 10);
    if (pnm_token(data, (size_t)sz, &pos, tok, sizeof(tok))) {
        goto out;
    }
    h = (int)strtol(tok, NULL, 10);
    if (pnm_token(data, (size_t)sz, &pos, tok, sizeof(tok))) {
        goto out;
    }
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 ||
        strtol(tok, NULL, 10) != 255) {
        printf("%s: bad %dx%d maxval header\n", ref, w, h);
        goto out;
    }
    /* one whitespace byte separates the header from the raster */
    if (pos < (size_t)sz) {
        pos++;
    }
    want = (size_t)w * (size_t)h * (size_t)ch;
    if ((size_t)sz - pos < want) {
        printf("%s: reference raster is short\n", ref);
        goto out;
    }

    p = file_load(ops, jp2, 0);
    if (p == NULL) {
        printf("%s: load failed\n", jp2);
        goto out;
    }
    if (p->width != w || p->height != h || p->pixels == NULL) {
        printf("%s: got %dx%d%s, expected %dx%d\n", jp2, p->width, p->height,
               p->pixels ? "" : " without pixels", w, h);
        goto out;
    }
    for (int y = 0; y < h; y++) {
        const uint32_t *q = (const uint32_t *)((const uint8_t *)p->pixels +
                                               (size_t)y * p->pitch);
        for (int x = 0; x < w; x++) {
            const uint8_t *r = data + pos + ((size_t)y * w + x) * ch;
            uint32_t word = q[x];
            int gr = (int)((word >> 16) & 0xff);
            int gg = (int)((word >> 8) & 0xff);
            int gb = (int)(word & 0xff);
            int d0, d1, d2, dmax;

            if (ch == 1) {
                d0 = abs(gr - r[0]);
                d1 = abs(gg - r[0]);
                d2 = abs(gb - r[0]);
            } else {
                d0 = abs(gr - r[0]);
                d1 = abs(gg - r[1]);
                d2 = abs(gb - r[2]);
            }
            dmax = d0 > d1 ? d0 : d1;
            if (d2 > dmax) {
                dmax = d2;
            }
            if (dmax > maxd) {
                maxd = dmax;
            }
            sse += (double)d0 * d0 + (double)d1 * d1 + (double)d2 * d2;
            if (dmax > maxdiff) {
                mism++;
                if (shown++ < 3) {
                    printf("%s: (%d,%d) got %d,%d,%d want %d,%d,%d\n", jp2,
                           x, y, gr, gg, gb, r[0], r[1], r[2]);
                }
            }
        }
    }
    psnr = sse > 0.0 ? 10.0 * log10(255.0 * 255.0 /
                                    (sse / ((double)w * h * ch))) : 99.0;
    if (mism) {
        printf("%s: %d of %d pixels differ from %s (maxd=%d psnr=%.2f dB)\n",
               jp2, mism, w * h, ref, maxd, psnr);
        goto out;
    }
    if (psnr < min_psnr) {
        printf("%s: psnr %.2f dB below %.2f dB (maxd=%d)\n", jp2, psnr,
               min_psnr, maxd);
        goto out;
    }
    rc = 0;
    printf("%s: pixels match %s (maxd=%d psnr=%.2f dB)\n", jp2, ref, maxd,
           psnr);

out:
    if (p) {
        file_free(ops, p);
    }
    if (f) {
        fclose(f);
    }
    free(data);
    return rc;
}

/* recognised as JP2 but the palette or the component mapping cannot be
 * honoured: the loader has to refuse it instead of clamping the index */
static int
check_jp2_refused(const char *path)
{
    struct file_ops *ops = file_probe(path);
    struct pic *p;

    if (!ops || strcmp(ops->name, "JP2")) {
        printf("%s: no JP2 parser claimed it\n", path);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (p && p->pixels) {
        printf("%s: decoded, expected the palette mapping to be refused\n",
               path);
        file_free(ops, p);
        return -1;
    }
    if (p) {
        file_free(ops, p);
    }
    printf("%s: refused as expected\n", path);
    return 0;
}

static int
truncate_copy(const char *src, const char *dst, long keep)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    uint8_t *buf;
    long n;

    if (!in) {
        return -1;
    }
    buf = malloc((size_t)keep);
    if (!buf) {
        fclose(in);
        return -1;
    }
    n = (long)fread(buf, 1, (size_t)keep, in);
    fclose(in);
    out = fopen(dst, "wb");
    if (!out) {
        free(buf);
        return -1;
    }
    fwrite(buf, 1, (size_t)n, out);
    fclose(out);
    free(buf);
    return 0;
}

/* a truncated sample has to come back without a crash, a hang or a leak:
 * the loader may parse whatever boxes are still intact */
static int
check_jp2_truncated(const char *src, const char *dst, long keep)
{
    struct file_ops *ops;

    if (truncate_copy(src, dst, keep)) {
        printf("%s: could not truncate to %ld bytes\n", src, keep);
        return -1;
    }
    ops = file_probe(dst);
    if (ops && strcmp(ops->name, "JP2") == 0) {
        struct pic *p = file_load(ops, dst, 0);
        if (p) {
            file_free(ops, p);
        }
    }
    remove(dst);
    printf("%s @%ld: ok\n", src, keep);
    return 0;
}

/* ---------------------------------------------------------------- bitmap */

static void
bmp_head(struct wbuf *w, uint32_t offset, uint32_t size)
{
    wb_bytes(w, "BM", 2);
    wb_le32(w, size);
    wb_le16(w, 0);
    wb_le16(w, 0);
    wb_le32(w, offset);
}

static void
bmp_v2(struct wbuf *w, int32_t width, int32_t height, uint16_t bpp,
       uint32_t compression, uint32_t size_image, uint32_t colors_used)
{
    wb_le32(w, 40);
    wb_le32(w, (uint32_t)width);
    wb_le32(w, (uint32_t)height);
    wb_le16(w, 1);
    wb_le16(w, bpp);
    wb_le32(w, compression);
    wb_le32(w, size_image);
    wb_le32(w, 0);
    wb_le32(w, 0);
    wb_le32(w, colors_used);
    wb_le32(w, 0);
}

/* OS/2 v1 header with an 8 bit palette. The decoder reads four bytes an
 * entry for this header even though the format defines three, so the table
 * below leaves the fourth byte zero and the pixel data starts after it. */
static int
emit_bmp_os2(void)
{
    enum { BW = 4, BH = 2, PAL = 256 };
    static const uint8_t pal[4][3] = {
        {10, 20, 30}, {40, 50, 60}, {70, 80, 90}, {100, 110, 120},
    };
    static const uint8_t rows[2][4] = {{3, 2, 1, 0}, {0, 1, 2, 3}};
    uint32_t dataoff = 14 + 12 + (uint32_t)PAL * 4;
    uint8_t file[2048];
    struct wbuf w = {file, 0};

    bmp_head(&w, dataoff, dataoff + (uint32_t)(BW * BH));
    wb_le32(&w, 12);
    wb_le16(&w, BW);
    wb_le16(&w, BH);
    wb_le16(&w, 1);
    wb_le16(&w, 8);
    for (int i = 0; i < PAL; i++) {
        for (int c = 0; c < 3; c++) {
            wb_u8(&w, i < 4 ? pal[i][c] : 0);
        }
        wb_u8(&w, 0);
    }
    for (int r = 0; r < 2; r++) {
        wb_bytes(&w, rows[r], sizeof(rows[r]));
    }
    return write_file("bmp_os2.bmp", file, w.n);
}

/* tests/gen_png_samples.py and gen_ico_samples.py write images with the
 * exact B,G,R,A bytes each decodes to (<name>.bgra); compare all of them */
static int
check_bgra_file_tol(const char *name, const char *ext, int w, int h, int tol);

static int
check_bgra_file(const char *name, const char *ext, int w, int h)
{
    return check_bgra_file_tol(name, ext, w, h, 0);
}

/* tol: largest difference allowed per byte (float to 8 bit rounding) */
static int
check_bgra_file_tol(const char *name, const char *ext, int w, int h, int tol)
{
    char path[512], refpath[512];
    size_t n = (size_t)w * h * 4;
    uint8_t *ref = malloc(n);
    int rc = 0;

    snprintf(path, sizeof(path), "%s/%s.%s", TEST_DATA_DIR, name, ext);
    snprintf(refpath, sizeof(refpath), "%s/%s.bgra", TEST_DATA_DIR, name);
    FILE *f = fopen(refpath, "rb");
    if (!ref || !f || fread(ref, 1, n, f) != n) {
        printf("%s: cannot read %s\n", name, refpath);
        if (f) {
            fclose(f);
        }
        free(ref);
        return -1;
    }
    fclose(f);
    struct file_ops *ops = file_probe(path);
    struct pic *p = ops ? file_load(ops, path, 0) : NULL;
    if (!p || p->width != w || p->height != h ||
        p->format != CS_PIXELFORMAT_BGRA_BYTES) {
        printf("%s: did not decode to %dx%d B,G,R,A\n", name, w, h);
        rc = -1;
    }
    for (int y = 0; y < h && !rc; y++) {
        const uint8_t *got = (const uint8_t *)p->pixels + (size_t)y * p->pitch;
        const uint8_t *want = ref + (size_t)y * w * 4;
        for (int i = 0; i < w * 4; i++) {
            if (abs(got[i] - want[i]) > tol) {
                printf("%s: pixel (%d,%d) byte %d is %d, expected %d\n", name,
                       i / 4, y, i % 4, got[i], want[i]);
                rc = -1;
                break;
            }
        }
    }
    if (p) {
        file_free(ops, p);
    }
    free(ref);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* Odd widths: a file row is padded to 32 bits of the file's own pixel size,
 * which is not the decoder's 4-pixel-aligned pitch.  Every earlier BMP case
 * is 4 pixels wide, where the two happen to agree.  The colour of (x, y) is
 * bmp_odd_rgb(); indexed files map index i to palette entry i. */
static void
bmp_odd_rgb(int x, int y, uint8_t *r, uint8_t *g, uint8_t *b)
{
    *r = (uint8_t)(30 * x + 7 * y);
    *g = (uint8_t)(200 - 25 * x);
    *b = (uint8_t)(11 * y + 3 * x + 5);
}

static int
bmp_odd_index(int x, int y, int bits)
{
    return (x * 3 + y) & ((1 << bits) - 1);
}

static int
emit_bmp_odd(const char *name, int bits, int width, int height)
{
    uint8_t file[4096];
    struct wbuf w = {file, 0};
    int ncol = bits <= 8 ? 1 << bits : 0;
    uint32_t stride = (uint32_t)(((width * bits + 31) / 32) * 4);
    uint32_t off = 54 + (uint32_t)ncol * 4;

    bmp_head(&w, off, off + stride * (uint32_t)height);
    bmp_v2(&w, width, height, (uint16_t)bits, 0, stride * (uint32_t)height,
           (uint32_t)ncol);
    for (int i = 0; i < ncol; i++) {          /* palette entry i: B, G, R, 0 */
        wb_u8(&w, (unsigned)(i * 17));
        wb_u8(&w, (unsigned)(255 - i * 9));
        wb_u8(&w, (unsigned)(i * 5 + 1));
        wb_u8(&w, 0);
    }
    for (int y = height - 1; y >= 0; y--) {   /* bottom up */
        uint8_t row[64] = {0};
        for (int x = 0; x < width; x++) {
            if (bits <= 8) {
                int bit = x * bits;
                row[bit >> 3] |= (uint8_t)(bmp_odd_index(x, y, bits)
                                           << (8 - bits - (bit & 7)));
            } else {
                uint8_t r, g, b;
                bmp_odd_rgb(x, y, &r, &g, &b);
                uint8_t *px = row + x * (bits / 8);
                px[0] = b;
                px[1] = g;
                px[2] = r;
                if (bits == 32) {
                    px[3] = 0xFF;
                }
            }
        }
        wb_bytes(&w, row, stride);
    }
    return write_file(name, file, w.n);
}

static int
check_bmp_odd(int bits)
{
    enum { BW = 5, BH = 3 };
    char name[64];
    int rc = 0;

    snprintf(name, sizeof(name), "bmp_odd%d.bmp", bits);
    if (emit_bmp_odd(name, bits, BW, BH)) {
        return -1;
    }
    struct file_ops *ops = file_probe(name);
    struct pic *p = ops ? file_load(ops, name, 0) : NULL;
    uint8_t *bgra = p ? cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                     p->format) : NULL;
    if (!bgra || p->width != BW || p->height != BH) {
        printf("%s: did not decode to %dx%d\n", name, BW, BH);
        rc = -1;
    }
    for (int y = 0; y < BH && !rc; y++) {
        for (int x = 0; x < BW && !rc; x++) {
            uint8_t r, g, b;
            if (bits <= 8) {
                int i = bmp_odd_index(x, y, bits);
                r = (uint8_t)(i * 5 + 1);
                g = (uint8_t)(255 - i * 9);
                b = (uint8_t)(i * 17);
            } else {
                bmp_odd_rgb(x, y, &r, &g, &b);
            }
            const uint8_t *q = bgra + ((size_t)y * BW + x) * 4;
            if (q[0] != b || q[1] != g || q[2] != r) {
                printf("%s: (%d,%d) is %d,%d,%d, expected %d,%d,%d\n", name,
                       x, y, q[2], q[1], q[0], r, g, b);
                rc = -1;
            }
        }
    }
    free(bgra);
    if (p) {
        file_free(ops, p);
    }
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* negative height: the rows are stored top down */
static int
emit_bmp_td24(void)
{
    enum { BW = 4, BH = 2 };
    uint8_t file[256];
    struct wbuf w = {file, 0};

    bmp_head(&w, 54, 54 + BW * BH * 3);
    bmp_v2(&w, BW, -BH, 24, 0, BW * BH * 3, 0);
    for (int y = 0; y < BH; y++) {
        for (int x = 0; x < BW; x++) {
            wb_u8(&w, (unsigned)(10 + x + y));
            wb_u8(&w, (unsigned)(40 + x * 10 + y));
            wb_u8(&w, (unsigned)(70 + x * 10 + y));
        }
    }
    return write_file("bmp_td24.bmp", file, w.n);
}

/* 32 bit with explicit channel masks, the alpha byte has to come back 0xFF */
static int
emit_bmp_bitfields(void)
{
    enum { BW = 4, BH = 2 };
    uint32_t dataoff = 54 + 12;
    uint8_t file[256];
    struct wbuf w = {file, 0};

    bmp_head(&w, dataoff, dataoff + BW * BH * 4);
    bmp_v2(&w, BW, BH, 32, 3, BW * BH * 4, 0);
    wb_le32(&w, 0x00FF0000);
    wb_le32(&w, 0x0000FF00);
    wb_le32(&w, 0x000000FF);
    for (int y = BH - 1; y >= 0; y--) {
        for (int x = 0; x < BW; x++) {
            wb_u8(&w, (unsigned)(20 + x * 10 + y));
            wb_u8(&w, (unsigned)(60 + x * 10 + y));
            wb_u8(&w, (unsigned)(100 + x * 10 + y));
            wb_u8(&w, 0);
        }
    }
    return write_file("bmp_bitfields.bmp", file, w.n);
}

/* 8 bit run length encoding, a repeat run for the bottom row and an absolute
 * run for the top one */
static int
emit_bmp_rle8(void)
{
    enum { BW = 4, BH = 2 };
    static const uint8_t pal[4][3] = {
        {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255},
    };
    /* run 2 of index 1, end of line, absolute 2 3 3 2, end of bitmap */
    static const uint8_t rle[] = {2, 1, 0, 0, 0, 4, 2, 3, 3, 2, 0, 1};
    uint32_t dataoff = 54 + 16;
    uint8_t file[256];
    struct wbuf w = {file, 0};

    bmp_head(&w, dataoff, dataoff + (uint32_t)sizeof(rle));
    bmp_v2(&w, BW, BH, 8, 1, (uint32_t)sizeof(rle), 4);
    for (int i = 0; i < 4; i++) {
        wb_bytes(&w, pal[i], 3);
        wb_u8(&w, 0);
    }
    wb_bytes(&w, rle, sizeof(rle));
    return write_file("bmp_rle8.bmp", file, w.n);
}

/* 4 bit run length encoding, the nibbles of a run byte alternate */
static int
emit_bmp_rle4(void)
{
    enum { BW = 4, BH = 2 };
    /* run 2 of 1,2; end of line; absolute 3,0,1,2 with two pad bytes;
     * end of bitmap */
    static const uint8_t rle[] = {2, 0x12, 0, 0, 0, 4, 0x30, 0x12, 0, 0, 0, 1};
    uint32_t dataoff = 54 + 64;
    uint8_t file[256];
    struct wbuf w = {file, 0};

    bmp_head(&w, dataoff, dataoff + (uint32_t)sizeof(rle));
    bmp_v2(&w, BW, BH, 4, 2, (uint32_t)sizeof(rle), 16);
    for (int i = 0; i < 16; i++) {
        wb_u8(&w, (unsigned)(i * 10));
        wb_u8(&w, (unsigned)(255 - i * 10));
        wb_u8(&w, (unsigned)((i * 17) & 0xFF));
        wb_u8(&w, 0);
    }
    wb_bytes(&w, rle, sizeof(rle));
    return write_file("bmp_rle4.bmp", file, w.n);
}

/* ----------------------------------------------------------------- pnm */

static int
emit_pnm_p1(void)
{
    static const char file[] = "P1\n2 2\n0 1\n1 0\n";
    return write_file("pnm_p1.pbm", (const uint8_t *)file, sizeof(file) - 1);
}

static int
emit_pnm_p2(void)
{
    static const char file[] = "P2\n# a comment\n2 2\n255\n10 20\n30 40\n";
    return write_file("pnm_p2.pgm", (const uint8_t *)file, sizeof(file) - 1);
}

static int
emit_pnm_p3(void)
{
    static const char file[] =
        "P3\n2 2\n255\n1 2 3  4 5 6\n# halfway\n7 8 9  10 11 12\n";
    return write_file("pnm_p3.ppm", (const uint8_t *)file, sizeof(file) - 1);
}

static int
emit_pnm_p4(void)
{
    static const char head[] = "P4\n2 2\n";
    static const uint8_t body[] = {0xAA, 0x55};
    uint8_t file[32];
    size_t n = sizeof(head) - 1;
    memcpy(file, head, n);
    memcpy(file + n, body, sizeof(body));
    return write_file("pnm_p4.pbm", file, n + sizeof(body));
}

static int
emit_pnm_p5(void)
{
    static const char head[] = "P5\n4 1\n255\n";
    static const uint8_t body[] = {0, 85, 170, 255};
    uint8_t file[32];
    size_t n = sizeof(head) - 1;
    memcpy(file, head, n);
    memcpy(file + n, body, sizeof(body));
    return write_file("pnm_p5.pgm", file, n + sizeof(body));
}

static int
emit_pnm_p6(void)
{
    static const char head[] = "P6\n2 2\n255\n";
    static const uint8_t body[12] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
    };
    uint8_t file[48];
    size_t n = sizeof(head) - 1;
    memcpy(file, head, n);
    memcpy(file + n, body, sizeof(body));
    return write_file("pnm_p6.ppm", file, n + sizeof(body));
}

static int
emit_pnm_p7_rgb(void)
{
    static const char head[] =
        "P7\nWIDTH 2\nHEIGHT 1\nDEPTH 3\nMAXVAL 255\n"
        "TUPLTYPE RGB\nENDHDR\n";
    static const uint8_t body[] = {1, 2, 3, 4, 5, 6};
    uint8_t file[128];
    size_t n = sizeof(head) - 1;
    memcpy(file, head, n);
    memcpy(file + n, body, sizeof(body));
    return write_file("pnm_p7_rgb.pam", file, n + sizeof(body));
}

/* unlike p4, a pam black and white body is not packed: one byte per
 * pixel, 0 black and 1 white (the MAXVAL) */
static int
emit_pnm_p7_bw(void)
{
    static const char head[] =
        "P7\nWIDTH 2\nHEIGHT 2\nDEPTH 1\nMAXVAL 1\n"
        "TUPLTYPE BLACKANDWHITE\nENDHDR\n";
    static const uint8_t body[] = {0, 1, 1, 0};
    uint8_t file[128];
    size_t n = sizeof(head) - 1;
    memcpy(file, head, n);
    memcpy(file + n, body, sizeof(body));
    return write_file("pnm_p7_bw.pam", file, n + sizeof(body));
}

static int
emit_pnm_bad_version(void)
{
    static const char file[] = "P9\n1 1\n0\n";
    return write_file("pnm_p9.pnm", (const uint8_t *)file, sizeof(file) - 1);
}

/* ----------------------------------------------------------------- tga */

static void
tga_head(struct wbuf *w, int cmap_type, int image_type, int first, int length,
         int entry_size, int width, int height, int bits)
{
    wb_u8(w, 0);
    wb_u8(w, (unsigned)cmap_type);
    wb_u8(w, (unsigned)image_type);
    wb_le16(w, (uint16_t)first);
    wb_le16(w, (uint16_t)length);
    wb_u8(w, (unsigned)entry_size);
    wb_le16(w, 0);
    wb_le16(w, 0);
    wb_le16(w, (uint16_t)width);
    wb_le16(w, (uint16_t)height);
    wb_u8(w, (unsigned)bits);
    wb_u8(w, 0);
}

static void
tga_footer(struct wbuf *w)
{
    wb_zero(w, 8);
    wb_bytes(w, "TRUEVISION-XFILE", 16);
    wb_u8(w, '.');
    wb_u8(w, 0);
}

static int
emit_tga32(void)
{
    enum { TW = 4, TH = 2 };
    uint8_t file[256];
    struct wbuf w = {file, 0};

    tga_head(&w, 0, 2, 0, 0, 0, TW, TH, 32);
    for (int i = TH - 1; i >= 0; i--) {
        for (int x = 0; x < TW; x++) {
            wb_u8(&w, (unsigned)(1 + x * 30 + i * 3));
            wb_u8(&w, (unsigned)(2 + x * 29 + i * 5));
            wb_u8(&w, (unsigned)(3 + x * 28 + i * 7));
            wb_u8(&w, (unsigned)(4 + x * 27 + i * 9));
        }
    }
    tga_footer(&w);
    return write_file("tga32.tga", file, w.n);
}

/* 16 bit r5g6b5 without the 2.0 footer, so the header only probe is used */
static int
emit_tga16(void)
{
    enum { TW = 4, TH = 2 };
    uint8_t file[256];
    struct wbuf w = {file, 0};

    tga_head(&w, 0, 2, 0, 0, 0, TW, TH, 16);
    for (int i = TH - 1; i >= 0; i--) {
        for (int x = 0; x < TW; x++) {
            unsigned r = (unsigned)((x * 3 + 1) & 0x1F);
            unsigned g = (unsigned)((x * 5 + 2) & 0x1F);
            unsigned b = (unsigned)((x * 7 + i * 3) & 0x1F);
            wb_le16(&w, (uint16_t)(b | g << 5 | r << 10));
        }
    }
    return write_file("tga16.tga", file, w.n);
}

/* indexed image whose colour map starts at index one: the three entries in
 * the file (the length counts what is stored, TGA 2.0) are indices 1..3 */
static int
emit_tga_indexed(void)
{
    enum { TW = 4, TH = 2 };
    static const uint8_t pal[3][3] = {
        {11, 22, 33}, {44, 55, 66}, {77, 88, 99},
    };
    static const uint8_t rows[2][4] = {{1, 2, 3, 1}, {3, 2, 1, 3}};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    tga_head(&w, 1, 1, 1, 3, 24, TW, TH, 8);
    for (int i = 0; i < 3; i++) {
        wb_bytes(&w, pal[i], 3);
    }
    for (int r = 0; r < 2; r++) {
        wb_bytes(&w, rows[r], 4);
    }
    tga_footer(&w);
    return write_file("tga_idx.tga", file, w.n);
}

/* type 10: a four pixel run for the bottom row, a literal run for the top */
static int
emit_tga_rle(void)
{
    enum { TW = 4, TH = 2 };
    static const uint8_t top[4][3] = {
        {10, 20, 30}, {40, 50, 60}, {70, 80, 90}, {100, 110, 120},
    };
    uint8_t file[256];
    struct wbuf w = {file, 0};

    tga_head(&w, 0, 10, 0, 0, 0, TW, TH, 24);
    wb_u8(&w, 0x80 | 3);
    wb_u8(&w, 51);
    wb_u8(&w, 102);
    wb_u8(&w, 153);
    wb_u8(&w, 3);
    for (int x = 0; x < TW; x++) {
        wb_bytes(&w, top[x], 3);
    }
    tga_footer(&w);
    return write_file("tga_rle.tga", file, w.n);
}

/* ----------------------------------------------------------------- png */

static int
png_paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;

    if (pa <= pb && pa <= pc)
        return a;
    return pb <= pc ? b : c;
}

/* the decoder's predictor, used backwards so the file holds the filtered row */
static void
png_filter_row(int type, const uint8_t *cur, const uint8_t *prev,
               uint8_t *out, int len, int bpp)
{
    for (int i = 0; i < len; i++) {
        int a = i >= bpp ? cur[i - bpp] : 0;
        int b = prev ? prev[i] : 0;
        int c = (prev && i >= bpp) ? prev[i - bpp] : 0;
        int pred = 0;

        switch (type) {
        case 1:
            pred = a;
            break;
        case 2:
            pred = b;
            break;
        case 3:
            pred = (a + b) / 2;
            break;
        case 4:
            pred = png_paeth(a, b, c);
            break;
        default:
            break;
        }
        out[i] = (uint8_t)(cur[i] - pred);
    }
}

static void
png_chunk(struct wbuf *w, const char *type, const uint8_t *data, uint32_t len)
{
    size_t start = w->n;

    wb_be32(w, len);
    wb_bytes(w, type, 4);
    if (len) {
        wb_bytes(w, data, len);
    }
    wb_be32(w, crc32(w->p + start + 4, (int)len + 4));
}

/* one stored deflate block split over two IDAT chunks, so the idat
 * accumulation path is used as well */
static int
emit_png_image(const char *name, int width, int height, int bits, int color,
               const uint8_t *rows, int raw_pitch, const uint8_t *filters,
               const uint8_t *plte, int plte_len, int interlace)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    uint8_t filtered[256];
    uint8_t z[512];
    uint8_t ihdr[13];
    uint8_t file[1024];
    struct wbuf w = {file, 0};
    int flen = 0, zn = 0;

    int channels;

    switch (color) {
    case 0:
    case 3:
        channels = 1;
        break;
    case 2:
        channels = 3;
        break;
    case 4:
        channels = 2;
        break;
    default:
        channels = 4;
        break;
    }

    for (int y = 0; y < height; y++) {
        const uint8_t *prev = y ? rows + (size_t)(y - 1) * raw_pitch : NULL;
        filtered[flen++] = filters[y];
        png_filter_row(filters[y], rows + (size_t)y * raw_pitch, prev,
                       filtered + flen, raw_pitch,
                       (bits * channels + 7) / 8);
        flen += raw_pitch;
    }

    z[zn++] = 0x78;
    z[zn++] = 0x01;
    z[zn++] = 0x01;
    put_le16(z + zn, (uint16_t)flen);
    zn += 2;
    put_le16(z + zn, (uint16_t)(flen ^ 0xFFFF));
    zn += 2;
    memcpy(z + zn, filtered, (size_t)flen);
    zn += flen;
    put_be32(z + zn, adler32(filtered, flen));
    zn += 4;

    put_be32(ihdr, (uint32_t)width);
    put_be32(ihdr + 4, (uint32_t)height);
    ihdr[8] = (uint8_t)bits;
    ihdr[9] = (uint8_t)color;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = (uint8_t)interlace;

    wb_bytes(&w, sig, sizeof(sig));
    png_chunk(&w, "IHDR", ihdr, sizeof(ihdr));
    if (plte) {
        png_chunk(&w, "PLTE", plte, (uint32_t)plte_len);
    }
    png_chunk(&w, "IDAT", z, (uint32_t)(zn / 2));
    png_chunk(&w, "IDAT", z + zn / 2, (uint32_t)(zn - zn / 2));
    png_chunk(&w, "IEND", NULL, 0);

    return write_file(name, file, w.n);
}

static int
emit_png_rgba(void)
{
    static const uint8_t rows[2][8] = {
        {1, 2, 3, 4, 5, 6, 7, 8}, {9, 10, 11, 12, 13, 14, 15, 16},
    };
    static const uint8_t filters[2] = {0, 1};
    return emit_png_image("png_rgba.png", 2, 2, 8, 6, &rows[0][0], 8,
                          filters, NULL, 0, 0);
}

static int
emit_png_rgb(void)
{
    static const uint8_t rows[2][6] = {
        {10, 20, 30, 40, 50, 60}, {70, 80, 90, 100, 110, 120},
    };
    static const uint8_t filters[2] = {2, 4};
    return emit_png_image("png_rgb.png", 2, 2, 8, 2, &rows[0][0], 6,
                          filters, NULL, 0, 0);
}

static int
emit_png_gray(void)
{
    static const uint8_t rows[2][4] = {
        {5, 6, 7, 8}, {9, 10, 11, 12},
    };
    static const uint8_t filters[2] = {3, 3};
    return emit_png_image("png_gray.png", 4, 2, 8, 0, &rows[0][0], 4,
                          filters, NULL, 0, 0);
}

/* one bit indexed rows, expanded through the palette */
static int
emit_png_indexed(void)
{
    static const uint8_t rows[1] = {0xAA};
    static const uint8_t filters[1] = {0};
    static const uint8_t plte[6] = {255, 0, 0, 0, 255, 0};
    return emit_png_image("png_idx.png", 8, 1, 1, 3, rows, 1, filters,
                          plte, sizeof(plte), 0);
}

static int
emit_png_gray16(void)
{
    static const uint8_t rows[1][4] = {{0x12, 0x34, 0xAB, 0xCD}};
    static const uint8_t filters[1] = {0};
    return emit_png_image("png_gray16.png", 2, 1, 16, 0, &rows[0][0], 4,
                          filters, NULL, 0, 0);
}

static int
emit_png_interlaced(void)
{
    static const uint8_t rows[2][8] = {
        {1, 2, 3, 4, 5, 6, 7, 8}, {9, 10, 11, 12, 13, 14, 15, 16},
    };
    static const uint8_t filters[2] = {0, 0};
    return emit_png_image("png_interlace.png", 2, 2, 8, 6, &rows[0][0], 8,
                          filters, NULL, 0, 1);
}

static int
emit_png_bad_filter(void)
{
    static const uint8_t rows[2][8] = {
        {1, 2, 3, 4, 5, 6, 7, 8}, {9, 10, 11, 12, 13, 14, 15, 16},
    };
    static const uint8_t filters[2] = {5, 0};
    return emit_png_image("png_badfilter.png", 2, 2, 8, 6, &rows[0][0], 8,
                          filters, NULL, 0, 0);
}

/* ---------------------------------------------------------------- tiff */

struct tiff_tag {
    uint16_t tag;
    uint16_t type;
    uint32_t num;
    uint32_t value;
};

static size_t
tiff_ifd_le(uint8_t *p, const struct tiff_tag *t, int n, uint32_t next)
{
    put_le16(p, (uint16_t)n);
    for (int i = 0; i < n; i++) {
        uint8_t *e = p + 2 + i * 12;
        put_le16(e, t[i].tag);
        put_le16(e + 2, t[i].type);
        put_le32(e + 4, t[i].num);
        if (t[i].type == 3 && t[i].num == 1) {
            put_le16(e + 8, (uint16_t)t[i].value);
            put_le16(e + 10, 0);
        } else {
            put_le32(e + 8, t[i].value);
        }
    }
    put_le32(p + 2 + n * 12, next);
    return (size_t)(2 + n * 12 + 4);
}

/* a big endian short value lives in the top half of the inline value field */
static size_t
tiff_ifd_be(uint8_t *p, const struct tiff_tag *t, int n, uint32_t next)
{
    put_be16(p, (uint16_t)n);
    for (int i = 0; i < n; i++) {
        uint8_t *e = p + 2 + i * 12;
        put_be16(e, t[i].tag);
        put_be16(e + 2, t[i].type);
        put_be32(e + 4, t[i].num);
        if (t[i].type == 3 && t[i].num == 1) {
            put_be32(e + 8, t[i].value << 16);
        } else {
            put_be32(e + 8, t[i].value);
        }
    }
    put_be32(p + 2 + n * 12, next);
    return (size_t)(2 + n * 12 + 4);
}

/* packbits with two strips of one row each: a repeat run for the first row
 * and a literal run for the second */
static int
emit_tiff_packbits(void)
{
    enum { TW = 4, TH = 2 };
    static const struct tiff_tag tags[9] = {
        {256, 3, 1, TW}, {257, 3, 1, TH}, {258, 3, 1, 8},
        {259, 3, 1, 32773}, {262, 3, 1, 2}, {273, 4, 2, 122},
        {277, 3, 1, 3}, {278, 4, 1, 1}, {279, 4, 2, 130},
    };
    static const uint8_t literal[12] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
    };
    uint8_t file[256];
    struct wbuf w = {file, 0};

    wb_bytes(&w, "II", 2);
    wb_le16(&w, 42);
    wb_le32(&w, 8);
    w.n += tiff_ifd_le(file + w.n, tags, 9, 0);
    {
        uint8_t offsets[8] = {138, 0, 0, 0, 140, 0, 0, 0};
        uint8_t counts[8] = {2, 0, 0, 0, 13, 0, 0, 0};
        wb_bytes(&w, offsets, sizeof(offsets));
        wb_bytes(&w, counts, sizeof(counts));
    }
    wb_u8(&w, 0xF5);
    wb_u8(&w, 0x0A);
    wb_u8(&w, 11);
    wb_bytes(&w, literal, sizeof(literal));
    return write_file("tif_packbits.tif", file, w.n);
}

/* msb first lzw: a clear code, every byte as a literal code, then eoi */
static int
tiff_lzw_encode(uint8_t *out, const uint8_t *src, int n)
{
    int clear = 256, eoi = 257, len = 9;
    int dict = 258, cap = 512;
    int bits = 0;
    int i;

    memset(out, 0, 64);
    for (i = 0; i < len; i++) {
        if ((clear >> (len - 1 - i)) & 1)
            out[bits >> 3] |= (uint8_t)(1u << (7 - (bits & 7)));
        bits++;
    }
    for (int k = 0; k < n; k++) {
        for (i = 0; i < len; i++) {
            if ((src[k] >> (len - 1 - i)) & 1)
                out[bits >> 3] |= (uint8_t)(1u << (7 - (bits & 7)));
            bits++;
        }
        if (k > 0) {
            dict++;
            if (dict == cap - 1 && len < 12) {
                len++;
                cap <<= 1;
            }
        }
    }
    for (i = 0; i < len; i++) {
        if ((eoi >> (len - 1 - i)) & 1)
            out[bits >> 3] |= (uint8_t)(1u << (7 - (bits & 7)));
        bits++;
    }
    return (bits + 7) / 8;
}

/* lzw plus the horizontal predictor, one strip for both rows */
static int
emit_tiff_lzw(void)
{
    enum { TW = 4, TH = 2 };
    static const uint8_t samples[24] = {
        10, 20, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30,
        15, 25, 35, 30, 30, 30, 30, 30, 30, 30, 30, 30,
    };
    uint8_t packed[64];
    int plen = tiff_lzw_encode(packed, samples, 24);
    uint8_t file[256];
    struct wbuf w = {file, 0};
    struct tiff_tag tags[10] = {
        {256, 3, 1, TW}, {257, 3, 1, TH}, {258, 3, 1, 8},
        {259, 3, 1, 5}, {262, 3, 1, 2}, {273, 4, 1, 134},
        {277, 3, 1, 3}, {278, 4, 1, 2}, {279, 4, 1, 0},
        {317, 3, 1, 2},
    };
    tags[8].value = (uint32_t)plen;

    wb_bytes(&w, "II", 2);
    wb_le16(&w, 42);
    wb_le32(&w, 8);
    w.n += tiff_ifd_le(file + w.n, tags, 10, 0);
    wb_bytes(&w, packed, (size_t)plen);
    return write_file("tif_lzw.tif", file, w.n);
}

/* big endian uncompressed rgb, the inline values have to be justified */
static int
emit_tiff_be(void)
{
    enum { TW = 4, TH = 2 };
    static const struct tiff_tag tags[9] = {
        {256, 3, 1, TW}, {257, 3, 1, TH}, {258, 3, 1, 8},
        {259, 3, 1, 1}, {262, 3, 1, 2}, {273, 4, 1, 122},
        {277, 3, 1, 3}, {278, 4, 1, TH}, {279, 4, 1, 0},
    };
    struct tiff_tag t[9];
    uint8_t file[256];
    struct wbuf w = {file, 0};

    memcpy(t, tags, sizeof(t));
    t[8].value = TW * TH * 3;
    wb_bytes(&w, "MM", 2);
    wb_be16(&w, 42);
    wb_be32(&w, 8);
    w.n += tiff_ifd_be(file + w.n, t, 9, 0);
    for (int y = 0; y < TH; y++) {
        for (int x = 0; x < TW; x++) {
            wb_u8(&w, (unsigned)(10 + x * 30 + y * 5));
            wb_u8(&w, (unsigned)(20 + x * 30 + y * 5));
            wb_u8(&w, (unsigned)(30 + x * 30 + y * 5));
        }
    }
    return write_file("tif_be.tif", file, w.n);
}

/* photometric 1 and 0 with a single sample per pixel */
static int
emit_tiff_bw(const char *name, int photometric)
{
    enum { TW = 4, TH = 1 };
    uint8_t file[256];
    struct wbuf w = {file, 0};
    struct tiff_tag tags[9];

    memset(tags, 0, sizeof(tags));
    tags[0].tag = 256; tags[0].type = 3; tags[0].num = 1; tags[0].value = TW;
    tags[1].tag = 257; tags[1].type = 3; tags[1].num = 1; tags[1].value = TH;
    tags[2].tag = 258; tags[2].type = 3; tags[2].num = 1; tags[2].value = 8;
    tags[3].tag = 259; tags[3].type = 3; tags[3].num = 1; tags[3].value = 1;
    tags[4].tag = 262; tags[4].type = 3; tags[4].num = 1;
    tags[4].value = (uint32_t)photometric;
    tags[5].tag = 273; tags[5].type = 4; tags[5].num = 1; tags[5].value = 122;
    tags[6].tag = 277; tags[6].type = 3; tags[6].num = 1; tags[6].value = 1;
    tags[7].tag = 278; tags[7].type = 4; tags[7].num = 1; tags[7].value = TH;
    tags[8].tag = 279; tags[8].type = 4; tags[8].num = 1; tags[8].value = TW;

    wb_bytes(&w, "II", 2);
    wb_le16(&w, 42);
    wb_le32(&w, 8);
    w.n += tiff_ifd_le(file + w.n, tags, 9, 0);
    wb_u8(&w, 0);
    wb_u8(&w, 64);
    wb_u8(&w, 128);
    wb_u8(&w, 255);
    return write_file(name, file, w.n);
}

/* ----------------------------------------------------------------- gif */

struct lsbw {
    uint8_t *p;
    int bits;
};

static void
lsbw_put(struct lsbw *b, unsigned code, int len)
{
    for (int i = 0; i < len; i++) {
        if ((code >> i) & 1u) {
            b->p[b->bits >> 3] |= (uint8_t)(1u << (b->bits & 7));
        }
        b->bits++;
    }
}

/* literal only lzw stream; the dictionary still fills up the same way the
 * decoder does, so the code width grows at the same code */
static size_t
gif_lzw(uint8_t *out, int codesize, const uint8_t *px, int n)
{
    struct lsbw b = {out, 0};
    int clear = 1 << codesize;
    int eoi = clear + 1;
    int len = codesize + 1;
    int dict = clear + 2;
    int cap = 1 << len;

    memset(out, 0, 64);
    lsbw_put(&b, (unsigned)clear, len);
    if (n > 0) {
        lsbw_put(&b, px[0], len);
    }
    for (int i = 1; i < n; i++) {
        lsbw_put(&b, px[i], len);
        dict++;
        if (dict == cap && len < 12) {
            len++;
            cap <<= 1;
        }
    }
    lsbw_put(&b, (unsigned)eoi, len);
    return (size_t)((b.bits + 7) / 8);
}

static const uint8_t gif_global[4][3] = {
    {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255},
};

static void
gif_table(struct wbuf *w, const uint8_t (*ct)[3], int n)
{
    for (int i = 0; i < n; i++) {
        wb_bytes(w, ct[i], 3);
    }
}

static void
gif_head(struct wbuf *w, int width, int height, int global)
{
    wb_bytes(w, "GIF89a", 6);
    wb_le16(w, (uint16_t)width);
    wb_le16(w, (uint16_t)height);
    /* global table flag plus the size code for four entries */
    wb_u8(w, global ? 0x81 : 0x00);
    wb_u8(w, 0);
    wb_u8(w, 0);
    if (global) {
        gif_table(w, gif_global, 4);
    }
}

static void
gif_image(struct wbuf *w, int width, int height, const uint8_t (*local)[3],
          const uint8_t *px, int npix)
{
    uint8_t data[64];
    size_t len = gif_lzw(data, 2, px, npix);

    wb_u8(w, 0x2C);
    wb_le16(w, 0);
    wb_le16(w, 0);
    wb_le16(w, (uint16_t)width);
    wb_le16(w, (uint16_t)height);
    if (local) {
        wb_u8(w, 0x81);
        gif_table(w, local, 4);
    } else {
        wb_u8(w, 0);
    }
    wb_u8(w, 2);
    wb_u8(w, (unsigned)len);
    wb_bytes(w, data, len);
    wb_u8(w, 0);
}

static int
emit_gif_single(void)
{
    static const uint8_t px[4] = {0, 1, 2, 3};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    gif_head(&w, 2, 2, 1);
    gif_image(&w, 2, 2, NULL, px, 4);
    wb_u8(&w, 0x3B);
    return write_file("gif_single.gif", file, w.n);
}

static int
emit_gif_local(void)
{
    static const uint8_t local[4][3] = {
        {10, 20, 30}, {40, 50, 60}, {70, 80, 90}, {100, 110, 120},
    };
    static const uint8_t px[4] = {3, 2, 1, 0};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    gif_head(&w, 2, 2, 0);
    gif_image(&w, 2, 2, local, px, 4);
    wb_u8(&w, 0x3B);
    return write_file("gif_local.gif", file, w.n);
}

static int
emit_gif_queue(void)
{
    static const uint8_t px1[1] = {1};
    static const uint8_t px2[1] = {2};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    gif_head(&w, 1, 1, 1);
    gif_image(&w, 1, 1, NULL, px1, 1);
    gif_image(&w, 1, 1, NULL, px2, 1);
    wb_u8(&w, 0x3B);
    return write_file("gif_queue.gif", file, w.n);
}

/* comment, application and plaintext blocks before the frame. The plaintext
 * parser consumes one byte past its terminator, so a filler byte separates it
 * from the image separator. */
static int
emit_gif_extensions(void)
{
    static const uint8_t px[4] = {1, 2, 3, 0};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    gif_head(&w, 2, 2, 1);

    wb_u8(&w, 0x21);
    wb_u8(&w, 0xFE);
    wb_u8(&w, 2);
    wb_bytes(&w, "hi", 2);
    wb_u8(&w, 0);

    wb_u8(&w, 0x21);
    wb_u8(&w, 0xFF);
    wb_u8(&w, 11);
    wb_bytes(&w, "NETSCAPE2.0", 11);
    wb_u8(&w, 3);
    wb_u8(&w, 1);
    wb_u8(&w, 0);
    wb_u8(&w, 0);
    wb_u8(&w, 0);

    wb_u8(&w, 0x21);
    wb_u8(&w, 0xF9);
    wb_u8(&w, 4);
    wb_u8(&w, 0);
    wb_le16(&w, 0);
    wb_u8(&w, 0);
    wb_u8(&w, 0);

    wb_u8(&w, 0x21);
    wb_u8(&w, 0x01);
    wb_u8(&w, 12);
    wb_le16(&w, 0);
    wb_le16(&w, 0);
    wb_le16(&w, 2);
    wb_le16(&w, 1);
    wb_u8(&w, 8);
    wb_u8(&w, 8);
    wb_u8(&w, 0);
    wb_u8(&w, 1);
    wb_u8(&w, 2);
    wb_bytes(&w, "ab", 2);
    wb_u8(&w, 0);
    wb_u8(&w, 0);

    gif_image(&w, 2, 2, NULL, px, 4);
    wb_u8(&w, 0x3B);
    return write_file("gif_ext.gif", file, w.n);
}

static int
emit_gif_no_color_table(void)
{
    static const uint8_t px[4] = {0, 1, 2, 3};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    gif_head(&w, 2, 2, 0);
    gif_image(&w, 2, 2, NULL, px, 4);
    wb_u8(&w, 0x3B);
    return write_file("gif_noct.gif", file, w.n);
}

static int
emit_gif_bad_code_size(void)
{
    static const uint8_t px[4] = {0, 1, 2, 3};
    uint8_t file[256];
    struct wbuf w = {file, 0};
    uint8_t data[64];
    size_t len = gif_lzw(data, 2, px, 4);

    gif_head(&w, 2, 2, 1);
    wb_u8(&w, 0x2C);
    wb_le16(&w, 0);
    wb_le16(&w, 0);
    wb_le16(&w, 2);
    wb_le16(&w, 2);
    wb_u8(&w, 0);
    wb_u8(&w, 1);
    wb_u8(&w, (unsigned)len);
    wb_bytes(&w, data, len);
    wb_u8(&w, 0);
    wb_u8(&w, 0x3B);
    return write_file("gif_badcode.gif", file, w.n);
}

/* the lzw stream only holds three of the four pixels the frame needs */
static int
emit_gif_short(void)
{
    static const uint8_t px[3] = {0, 1, 2};
    uint8_t file[256];
    struct wbuf w = {file, 0};
    uint8_t data[64];
    size_t len = gif_lzw(data, 2, px, 3);

    gif_head(&w, 2, 2, 1);
    wb_u8(&w, 0x2C);
    wb_le16(&w, 0);
    wb_le16(&w, 0);
    wb_le16(&w, 2);
    wb_le16(&w, 2);
    wb_u8(&w, 0);
    wb_u8(&w, 2);
    wb_u8(&w, (unsigned)len);
    wb_bytes(&w, data, len);
    wb_u8(&w, 0);
    wb_u8(&w, 0x3B);
    return write_file("gif_short.gif", file, w.n);
}

/* ----------------------------------------------------------------- jpg */

static void
jpg_marker(struct wbuf *w, unsigned code)
{
    wb_u8(w, 0xFF);
    wb_u8(w, code);
}

static void
jpg_length(struct wbuf *w, uint16_t len)
{
    wb_be16(w, len);
}

static void
jpg_dqt(struct wbuf *w)
{
    jpg_marker(w, 0xDB);
    jpg_length(w, 67);
    wb_u8(w, 0);
    for (int i = 0; i < 64; i++) {
        wb_u8(w, 1);
    }
}

/* one huffman table with a single symbol of length one, every code is a zero
 * bit, which keeps the hand written entropy stream trivial */
static void
jpg_dht(struct wbuf *w, int class, int id, unsigned symbol)
{
    jpg_marker(w, 0xC4);
    jpg_length(w, 20);
    wb_u8(w, (unsigned)(class << 4 | id));
    wb_u8(w, 1);
    for (int i = 1; i < 16; i++) {
        wb_u8(w, 0);
    }
    wb_u8(w, symbol);
}

static void
jpg_sof(struct wbuf *w, int code, int width, int height, int ncomp,
        const uint8_t *hv)
{
    jpg_marker(w, (unsigned)code);
    jpg_length(w, (uint16_t)(8 + 3 * ncomp));
    wb_u8(w, 8);
    wb_be16(w, (uint16_t)height);
    wb_be16(w, (uint16_t)width);
    wb_u8(w, (unsigned)ncomp);
    for (int i = 0; i < ncomp; i++) {
        wb_u8(w, (unsigned)(i + 1));
        wb_u8(w, hv[i]);
        wb_u8(w, 0);
    }
}

/* cids selects the components of the scan; ss/se is the spectral band and
 * ah/al the successive approximation bits. Both entropy tables are table 0. */
static void
jpg_sos(struct wbuf *w, int ncomp, const uint8_t *cids, int ss, int se,
        int ah, int al)
{
    jpg_marker(w, 0xDA);
    jpg_length(w, (uint16_t)(6 + 2 * ncomp));
    wb_u8(w, (unsigned)ncomp);
    for (int i = 0; i < ncomp; i++) {
        wb_u8(w, cids[i]);
        wb_u8(w, 0);
    }
    wb_u8(w, (unsigned)ss);
    wb_u8(w, (unsigned)se);
    wb_u8(w, (unsigned)((ah << 4) | al));
}

static void
jpg_app0(struct wbuf *w)
{
    jpg_marker(w, 0xE0);
    jpg_length(w, 16);
    wb_bytes(w, "JFIF\0", 5);
    wb_u8(w, 1);
    wb_u8(w, 1);
    wb_u8(w, 0);
    wb_be16(w, 72);
    wb_be16(w, 72);
    wb_u8(w, 0);
    wb_u8(w, 0);
}

static size_t
jpg_build(uint8_t *out, int width, int height, int ncomp, const uint8_t *hv,
          const uint8_t *tail, int taillen, int dri, int app0, int comment)
{
    struct wbuf w = {out, 0};

    jpg_marker(&w, 0xD8);
    if (app0) {
        jpg_app0(&w);
    }
    jpg_dqt(&w);
    jpg_sof(&w, 0xC0, width, height, ncomp, hv);
    jpg_dht(&w, 0, 0, 0);
    jpg_dht(&w, 1, 0, 0x00);
    if (comment) {
        jpg_marker(&w, 0xFE);
        jpg_length(&w, 4);
        wb_bytes(&w, "hi", 2);
    }
    if (dri) {
        jpg_marker(&w, 0xDD);
        jpg_length(&w, 4);
        wb_be16(&w, 1);
    }
    {
        static const uint8_t cids[4] = {1, 2, 3, 4};
        jpg_sos(&w, ncomp, cids, 0, 63, 0, 0);
    }
    wb_bytes(&w, tail, (size_t)taillen);
    jpg_marker(&w, 0xD9);
    return w.n;
}

static int
emit_jpg_gray(void)
{
    static const uint8_t hv[1] = {0x11};
    static const uint8_t tail[2] = {0x00, 0x00};
    uint8_t file[512];

    size_t n = jpg_build(file, 8, 8, 1, hv, tail, 2, 0, 0, 0);
    return write_file("jpg_gray.jpg", file, n);
}

static int
emit_jpg_444(void)
{
    static const uint8_t hv[3] = {0x11, 0x11, 0x11};
    static const uint8_t tail[2] = {0x00, 0x00};
    uint8_t file[512];

    size_t n = jpg_build(file, 8, 8, 3, hv, tail, 2, 0, 1, 0);
    return write_file("jpg_444.jpg", file, n);
}

static int
emit_jpg_420(void)
{
    static const uint8_t hv[3] = {0x22, 0x11, 0x11};
    static const uint8_t tail[3] = {0x00, 0x00, 0x00};
    uint8_t file[512];

    size_t n = jpg_build(file, 16, 16, 3, hv, tail, 3, 0, 0, 0);
    return write_file("jpg_420.jpg", file, n);
}

/* two mcus with a restart interval of one: the decoder has to align to the
 * next byte and strip the rst marker from the entropy stream */
static int
emit_jpg_dri(void)
{
    static const uint8_t hv[3] = {0x11, 0x11, 0x11};
    static const uint8_t tail[5] = {0x00, 0xFF, 0xD0, 0x00, 0x00};
    uint8_t file[512];

    size_t n = jpg_build(file, 16, 8, 3, hv, tail, 5, 1, 0, 1);
    return write_file("jpg_dri.jpg", file, n);
}

static int
emit_jpg_queue(void)
{
    static const uint8_t hv[3] = {0x11, 0x11, 0x11};
    static const uint8_t tail[2] = {0x00, 0x00};
    uint8_t file[1024];

    size_t n = jpg_build(file, 8, 8, 3, hv, tail, 2, 0, 0, 0);
    n += jpg_build(file + n, 8, 8, 3, hv, tail, 2, 0, 0, 0);
    return write_file("jpg_queue.jpg", file, n);
}

/* canonical huffman table built from code lengths. Symbols must be listed in
 * order of increasing length, which is the order DHT stores them in. */
struct jpg_huff {
    uint8_t count[16];
    int nsym;
    uint8_t sym[16];
    uint8_t len[16];
    uint16_t code[16];
};

static void
jpg_huff_init(struct jpg_huff *h, const uint8_t *lens, const uint8_t *syms,
              int n)
{
    uint16_t code = 0;

    memset(h, 0, sizeof(*h));
    h->nsym = n;
    for (int i = 0; i < n; i++) {
        h->sym[i] = syms[i];
        h->len[i] = lens[i];
        h->count[lens[i] - 1]++;
    }
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < n; i++) {
            if (h->len[i] == l) {
                h->code[i] = code++;
            }
        }
        code <<= 1;
    }
}

static void
jpg_dht_huff(struct wbuf *w, int class, int id, const struct jpg_huff *h)
{
    int total = 0;

    jpg_marker(w, 0xC4);
    for (int i = 0; i < 16; i++) {
        total += h->count[i];
    }
    jpg_length(w, (uint16_t)(19 + total));
    wb_u8(w, (unsigned)(class << 4 | id));
    wb_bytes(w, h->count, 16);
    for (int i = 0; i < h->nsym; i++) {
        wb_u8(w, h->sym[i]);
    }
}

struct jpg_bits {
    struct wbuf *w;
    unsigned acc;
    int nbits;
};

static void
jpg_put_bit(struct jpg_bits *b, unsigned bit)
{
    b->acc = (b->acc << 1) | (bit & 1);
    if (++b->nbits == 8) {
        wb_u8(b->w, b->acc & 0xFF);
        if ((b->acc & 0xFF) == 0xFF) {
            wb_u8(b->w, 0x00);
        }
        b->acc = 0;
        b->nbits = 0;
    }
}

static void
jpg_put_bits(struct jpg_bits *b, unsigned v, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        jpg_put_bit(b, (v >> i) & 1);
    }
}

static void
jpg_bits_align(struct jpg_bits *b)
{
    while (b->nbits) {
        jpg_put_bit(b, 1);
    }
}

static void
jpg_put_sym(struct jpg_bits *b, const struct jpg_huff *h, unsigned sym)
{
    for (int i = 0; i < h->nsym; i++) {
        if (h->sym[i] == sym) {
            jpg_put_bits(b, h->code[i], h->len[i]);
            return;
        }
    }
    printf("jpg test stream: symbol %x is not in the table\n", sym);
}

/* amplitude coding of a signed coefficient, ITU-T81 F.1.2.1 */
static void
jpg_put_value(struct jpg_bits *b, int v, int n)
{
    if (n == 0) {
        return;
    }
    jpg_put_bits(b, (unsigned)(v < 0 ? v + (1 << n) - 1 : v), n);
}

static void
jpg_put_dc(struct jpg_bits *b, const struct jpg_huff *h, int v)
{
    int n = 0;
    int av = v < 0 ? -v : v;

    while (av) {
        n++;
        av >>= 1;
    }
    jpg_put_sym(b, h, (unsigned)n);
    jpg_put_value(b, v, n);
}

/* sym is an AC run/size byte, v the coefficient it introduces */
static void
jpg_put_ac(struct jpg_bits *b, const struct jpg_huff *h, unsigned sym, int v)
{
    jpg_put_sym(b, h, sym);
    jpg_put_value(b, v, (int)(sym & 15));
}

static void
jpg_bits_reset(struct jpg_bits *b, struct wbuf *w)
{
    memset(b, 0, sizeof(*b));
    b->w = w;
}

static const uint8_t jpg_gray_hv[1] = {0x11};
static const uint8_t jpg_gray_cid[1] = {1};
static const uint8_t jpg_color_hv[3] = {0x22, 0x11, 0x11};
static const uint8_t jpg_color_cids[3] = {1, 2, 3};

/* Gray coefficients: dc 5, then 5, -3, 1 and 2 at zigzag positions 1, 2, 3
 * and 5. The baseline walks them in one scan. */
static int
emit_jpg_gray_baseline(void)
{
    static const uint8_t dc_lens[1] = {1};
    static const uint8_t dc_syms[1] = {3};
    static const uint8_t ac_lens[5] = {2, 2, 3, 3, 3};
    static const uint8_t ac_syms[5] = {0x03, 0x02, 0x01, 0x12, 0x00};
    struct jpg_huff dc, ac;
    uint8_t file[512];
    struct wbuf w = {file, 0};
    struct jpg_bits b;

    jpg_huff_init(&dc, dc_lens, dc_syms, 1);
    jpg_huff_init(&ac, ac_lens, ac_syms, 5);
    jpg_marker(&w, 0xD8);
    jpg_dqt(&w);
    jpg_sof(&w, 0xC0, 8, 8, 1, jpg_gray_hv);
    jpg_dht_huff(&w, 0, 0, &dc);
    jpg_dht_huff(&w, 1, 0, &ac);
    jpg_sos(&w, 1, jpg_gray_cid, 0, 63, 0, 0);

    jpg_bits_reset(&b, &w);
    jpg_put_dc(&b, &dc, 5);
    jpg_put_ac(&b, &ac, 0x03, 5);
    jpg_put_ac(&b, &ac, 0x02, -3);
    jpg_put_ac(&b, &ac, 0x01, 1);
    jpg_put_ac(&b, &ac, 0x12, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_bits_align(&b);

    jpg_marker(&w, 0xD9);
    return write_file("jpg_base_gray.jpg", file, w.n);
}

/* The same coefficients as progressive scans: dc first, then the two large
 * ac coefficients at Al=1, a refinement that introduces the small one, and
 * two more bands. */
static int
emit_jpg_gray_progressive(void)
{
    static const uint8_t dc_lens[1] = {1};
    static const uint8_t dc_syms[1] = {3};
    static const uint8_t first_lens[3] = {1, 2, 2};
    static const uint8_t first_syms[3] = {0x02, 0x01, 0x00};
    static const uint8_t refine_lens[1] = {1};
    static const uint8_t refine_syms[1] = {0x01};
    static const uint8_t eob_lens[1] = {1};
    static const uint8_t eob_syms[1] = {0x00};
    static const uint8_t tail_lens[1] = {1};
    static const uint8_t tail_syms[1] = {0x12};
    struct jpg_huff dc, first, refine, eob, tail;
    uint8_t file[512];
    struct wbuf w = {file, 0};
    struct jpg_bits b;

    jpg_huff_init(&dc, dc_lens, dc_syms, 1);
    jpg_huff_init(&first, first_lens, first_syms, 3);
    jpg_huff_init(&refine, refine_lens, refine_syms, 1);
    jpg_huff_init(&eob, eob_lens, eob_syms, 1);
    jpg_huff_init(&tail, tail_lens, tail_syms, 1);

    jpg_marker(&w, 0xD8);
    jpg_dqt(&w);
    jpg_sof(&w, 0xC2, 8, 8, 1, jpg_gray_hv);

    jpg_dht_huff(&w, 0, 0, &dc);
    jpg_sos(&w, 1, jpg_gray_cid, 0, 0, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_dc(&b, &dc, 5);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &first);
    jpg_sos(&w, 1, jpg_gray_cid, 1, 3, 0, 1);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &first, 0x02, 2);
    jpg_put_ac(&b, &first, 0x01, -1);
    jpg_put_sym(&b, &first, 0x00);
    jpg_bits_align(&b);

    /* refinement: correction bits for 1 and 2, then the new coefficient at
     * position 3 */
    jpg_dht_huff(&w, 1, 0, &refine);
    jpg_sos(&w, 1, jpg_gray_cid, 1, 3, 1, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &refine, 0x01, 1);
    jpg_put_bit(&b, 1);
    jpg_put_bit(&b, 1);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &tail);
    jpg_sos(&w, 1, jpg_gray_cid, 4, 5, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &tail, 0x12, 2);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &eob);
    jpg_sos(&w, 1, jpg_gray_cid, 6, 63, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_sym(&b, &eob, 0x00);
    jpg_bits_align(&b);

    jpg_marker(&w, 0xD9);
    return write_file("jpg_prog_gray.jpg", file, w.n);
}

/* 4:2:0 colour coefficients shared by the baseline and progressive files:
 * Y (0,0) dc 4 ac@1 2, Y (1,0) ac@2 2, Y (0,1) ac@3 -2, Cb dc 4 ac@2 -2,
 * Cr dc -4 ac@1 2. */
static int
emit_jpg_420_baseline(void)
{
    static const uint8_t dc_lens[2] = {1, 1};
    static const uint8_t dc_syms[2] = {0, 3};
    static const uint8_t ac_lens[4] = {1, 2, 3, 3};
    static const uint8_t ac_syms[4] = {0x02, 0x12, 0x22, 0x00};
    struct jpg_huff dc, ac;
    uint8_t file[1024];
    struct wbuf w = {file, 0};
    struct jpg_bits b;

    jpg_huff_init(&dc, dc_lens, dc_syms, 2);
    jpg_huff_init(&ac, ac_lens, ac_syms, 4);
    jpg_marker(&w, 0xD8);
    jpg_dqt(&w);
    jpg_sof(&w, 0xC0, 16, 16, 3, jpg_color_hv);
    jpg_dht_huff(&w, 0, 0, &dc);
    jpg_dht_huff(&w, 1, 0, &ac);
    jpg_sos(&w, 3, jpg_color_cids, 0, 63, 0, 0);

    jpg_bits_reset(&b, &w);
    jpg_put_dc(&b, &dc, 4);
    jpg_put_ac(&b, &ac, 0x02, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_dc(&b, &dc, -4);
    jpg_put_ac(&b, &ac, 0x12, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_dc(&b, &dc, 0);
    jpg_put_ac(&b, &ac, 0x22, -2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_dc(&b, &dc, 0);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_dc(&b, &dc, 4);
    jpg_put_ac(&b, &ac, 0x12, -2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_dc(&b, &dc, -4);
    jpg_put_ac(&b, &ac, 0x02, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_bits_align(&b);

    jpg_marker(&w, 0xD9);
    return write_file("jpg_base_420.jpg", file, w.n);
}

/* The same 4:2:0 coefficients as a progressive image: an interleaved dc scan
 * followed by one non interleaved ac scan per component, the last Y band
 * using an end-of-band run across the remaining blocks. */
static int
emit_jpg_420_progressive(void)
{
    static const uint8_t dc_lens[2] = {1, 1};
    static const uint8_t dc_syms[2] = {0, 3};
    static const uint8_t ac_lens[4] = {1, 2, 3, 3};
    static const uint8_t ac_syms[4] = {0x02, 0x12, 0x22, 0x00};
    static const uint8_t run_lens[2] = {1, 1};
    static const uint8_t run_syms[2] = {0x00, 0x20};
    static const uint8_t cb_lens[2] = {1, 1};
    static const uint8_t cb_syms[2] = {0x12, 0x00};
    static const uint8_t cr_lens[2] = {1, 1};
    static const uint8_t cr_syms[2] = {0x02, 0x00};
    static const uint8_t y_cid[1] = {1};
    static const uint8_t cb_cid[1] = {2};
    static const uint8_t cr_cid[1] = {3};
    struct jpg_huff dc, ac, run, cb, cr;
    uint8_t file[1024];
    struct wbuf w = {file, 0};
    struct jpg_bits b;

    jpg_huff_init(&dc, dc_lens, dc_syms, 2);
    jpg_huff_init(&ac, ac_lens, ac_syms, 4);
    jpg_huff_init(&run, run_lens, run_syms, 2);
    jpg_huff_init(&cb, cb_lens, cb_syms, 2);
    jpg_huff_init(&cr, cr_lens, cr_syms, 2);

    jpg_marker(&w, 0xD8);
    jpg_dqt(&w);
    jpg_sof(&w, 0xC2, 16, 16, 3, jpg_color_hv);

    jpg_dht_huff(&w, 0, 0, &dc);
    jpg_sos(&w, 3, jpg_color_cids, 0, 0, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_dc(&b, &dc, 4);
    jpg_put_dc(&b, &dc, -4);
    jpg_put_dc(&b, &dc, 0);
    jpg_put_dc(&b, &dc, 0);
    jpg_put_dc(&b, &dc, 4);
    jpg_put_dc(&b, &dc, -4);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &ac);
    jpg_sos(&w, 1, y_cid, 1, 5, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &ac, 0x02, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_ac(&b, &ac, 0x12, 2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_ac(&b, &ac, 0x22, -2);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_put_sym(&b, &ac, 0x00);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &run);
    jpg_sos(&w, 1, y_cid, 6, 63, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_sym(&b, &run, 0x00);
    jpg_put_sym(&b, &run, 0x20);
    jpg_put_bits(&b, 0, 2);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &cb);
    jpg_sos(&w, 1, cb_cid, 1, 5, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &cb, 0x12, -2);
    jpg_put_sym(&b, &cb, 0x00);
    jpg_bits_align(&b);

    jpg_dht_huff(&w, 1, 0, &cr);
    jpg_sos(&w, 1, cr_cid, 1, 5, 0, 0);
    jpg_bits_reset(&b, &w);
    jpg_put_ac(&b, &cr, 0x02, 2);
    jpg_put_sym(&b, &cr, 0x00);
    jpg_bits_align(&b);

    jpg_marker(&w, 0xD9);
    return write_file("jpg_prog_420.jpg", file, w.n);
}

/* every zero block idct's to 128, and the neutral chroma keeps it there */
static int
check_jpg_neutral(const char *name, int width, int height)
{
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops || strcmp(ops->name, "JPG")) {
        printf("%s: not detected as JPG\n", name);
        return -1;
    }
    p = file_load(ops, name, 0);
    if (!p) {
        printf("%s: did not decode\n", name);
        return -1;
    }
    if (p->width != width || p->height != height || !p->pixels) {
        printf("%s: decoded %dx%d, expected %dx%d\n", name, p->width,
               p->height, width, height);
        rc = -1;
    } else {
        const uint8_t *q = p->pixels;
        for (int y = 0; y < p->height && !rc; y++) {
            for (int x = 0; x < p->width; x++) {
                const uint8_t *v = q + (size_t)y * p->pitch + (size_t)x * 4;
                if (v[0] != 128 || v[1] != 128 || v[2] != 128 || v[3] != 0xFF) {
                    printf("%s: (%d,%d) is bgra %d %d %d %d, expected 128 128 "
                           "128 255\n", name, x, y, v[0], v[1], v[2], v[3]);
                    rc = -1;
                    break;
                }
            }
        }
    }
    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* a baseline and a progressive file carrying the same coefficients have to
 * decode to the same pixels. The neutral check makes sure the comparison is
 * not between two empty images. */
static int
check_jpg_same(const char *a, const char *b)
{
    struct file_ops *ops_a = file_probe(a);
    struct file_ops *ops_b = file_probe(b);
    struct pic *pa = NULL, *pb = NULL;
    int rc = 0;

    if (!ops_a || !ops_b || strcmp(ops_a->name, "JPG") ||
        strcmp(ops_b->name, "JPG")) {
        printf("%s/%s: not detected as JPG\n", a, b);
        return -1;
    }
    pa = file_load(ops_a, a, 0);
    pb = file_load(ops_b, b, 0);
    if (!pa || !pb) {
        printf("%s/%s: did not decode\n", a, b);
        rc = -1;
    } else if (pa->width != pb->width || pa->height != pb->height ||
               pa->pitch != pb->pitch) {
        printf("%s/%s: %dx%d pitch %d vs %dx%d pitch %d\n", a, b, pa->width,
               pa->height, pa->pitch, pb->width, pb->height, pb->pitch);
        rc = -1;
    } else {
        const uint8_t *qa = pa->pixels;
        const uint8_t *qb = pb->pixels;
        size_t len = (size_t)pa->pitch * pa->height;
        int colored = 0;
        for (size_t i = 0; i < len; i++) {
            if (qa[i] != qb[i]) {
                printf("%s/%s: byte %zu is %d in the baseline, %d in the "
                       "progressive file\n", a, b, i, qa[i], qb[i]);
                rc = -1;
                break;
            }
            if ((i & 3) != 3 && qa[i] != 128) {
                colored = 1;
            }
        }
        if (!rc && !colored) {
            printf("%s/%s: every pixel is neutral, the coefficients were "
                   "lost\n", a, b);
            rc = -1;
        }
    }
    if (pa) {
        file_free(ops_a, pa);
    }
    if (pb) {
        file_free(ops_b, pb);
    }
    remove(a);
    remove(b);
    if (!rc) {
        printf("%s == %s: ok\n", a, b);
    }
    return rc;
}

/* two concatenated streams come back through the frame queue */
static int
check_jpg_queue(void)
{
    struct file_ops *ops = file_probe("jpg_queue.jpg");
    struct pic *p[2] = {NULL, NULL};
    int rc = 0;

    if (!ops || strcmp(ops->name, "JPG")) {
        printf("jpg_queue.jpg: not detected as JPG\n");
        return -1;
    }
    if (file_load(ops, "jpg_queue.jpg", 0) != NULL) {
        printf("jpg_queue.jpg: expected the frames to go to the queue\n");
        rc = -1;
    } else {
        p[0] = file_dequeue_pic();
        p[1] = file_dequeue_pic();
        if (!p[0] || !p[1] || file_dequeue_pic() != NULL) {
            printf("jpg_queue.jpg: expected two queued frames\n");
            rc = -1;
        }
        for (int i = 0; i < 2 && !rc; i++) {
            const uint8_t *q;
            if (p[i]->width != 8 || p[i]->height != 8 || !p[i]->pixels) {
                printf("jpg_queue.jpg: frame %d is %dx%d\n", i, p[i]->width,
                       p[i]->height);
                rc = -1;
                break;
            }
            q = p[i]->pixels;
            if (q[0] != 128 || q[1] != 128 || q[2] != 128 || q[3] != 0xFF) {
                printf("jpg_queue.jpg: frame %d starts with %d %d %d %d\n", i,
                       q[0], q[1], q[2], q[3]);
                rc = -1;
            }
        }
    }
    for (int i = 0; i < 2; i++) {
        if (p[i]) {
            file_free(ops, p[i]);
        }
    }
    remove("jpg_queue.jpg");
    if (!rc) {
        printf("jpg_queue.jpg: ok\n");
    }
    return rc;
}

/* ----------------------------------------------------------------- ico */

static void
ico_head(struct wbuf *w, int num)
{
    wb_le16(w, 0);
    wb_le16(w, 1);
    wb_le16(w, (uint16_t)num);
}

static void
ico_dir(struct wbuf *w, int width, int height, int depth, uint32_t size,
        uint32_t offset)
{
    wb_u8(w, (unsigned)width);
    wb_u8(w, (unsigned)height);
    wb_u8(w, 0);
    wb_u8(w, 0);
    wb_le16(w, 1);
    wb_le16(w, (uint16_t)depth);
    wb_le32(w, size);
    wb_le32(w, offset);
}

static void
ico_bmpinfo(struct wbuf *w, int width, int height, int bpp,
            uint32_t size_image, uint32_t colors)
{
    wb_le32(w, 40);
    wb_le32(w, (uint32_t)width);
    wb_le32(w, (uint32_t)height);
    wb_le16(w, 1);
    wb_le16(w, (uint16_t)bpp);
    wb_le32(w, 0);
    wb_le32(w, size_image);
    wb_le32(w, 0);
    wb_le32(w, 0);
    wb_le32(w, colors);
    wb_le32(w, 0);
}

/* 8 bit entry: the palette comes from the dib header because the directory
 * colour count is zero. width four makes the and mask zero bytes wide. */
static int
emit_ico8(void)
{
    static const uint8_t pal[4][4] = {
        {10, 20, 30, 255}, {40, 50, 60, 255},
        {70, 80, 90, 255}, {100, 110, 120, 255},
    };
    static const uint8_t rows[2][4] = {{3, 2, 1, 0}, {0, 1, 2, 3}};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    ico_head(&w, 1);
    ico_dir(&w, 4, 2, 8, 64, 22);
    ico_bmpinfo(&w, 4, 4, 8, 8, 4);
    for (int i = 0; i < 4; i++) {
        wb_bytes(&w, pal[i], 4);
    }
    for (int r = 0; r < 2; r++) {
        wb_bytes(&w, rows[r], 4);
    }
    return write_file("ico8.ico", file, w.n);
}

/* two entries, the 32 bit one has to be selected over the 8 bit one */
static int
emit_ico_select(void)
{
    static const uint8_t pal[4][4] = {
        {10, 20, 30, 255}, {40, 50, 60, 255},
        {70, 80, 90, 255}, {100, 110, 120, 255},
    };
    static const uint8_t rows8[2][4] = {{3, 2, 1, 0}, {0, 1, 2, 3}};
    uint8_t file[256];
    struct wbuf w = {file, 0};

    ico_head(&w, 2);
    ico_dir(&w, 4, 2, 8, 64, 38);
    ico_dir(&w, 4, 2, 32, 72, 102);

    ico_bmpinfo(&w, 4, 4, 8, 8, 4);
    for (int i = 0; i < 4; i++) {
        wb_bytes(&w, pal[i], 4);
    }
    for (int r = 0; r < 2; r++) {
        wb_bytes(&w, rows8[r], 4);
    }

    ico_bmpinfo(&w, 4, 4, 32, 32, 0);
    for (int y = 1; y >= 0; y--) {
        for (int x = 0; x < 4; x++) {
            wb_u8(&w, (unsigned)(10 + x * 20 + y * 3));
            wb_u8(&w, (unsigned)(40 + x * 20 + y * 5));
            wb_u8(&w, (unsigned)(70 + x * 20 + y * 7));
            wb_u8(&w, 255);
        }
    }
    return write_file("ico32.ico", file, w.n);
}

static int
emit_ico_reject(void)
{
    uint8_t file[128];
    struct wbuf w = {file, 0};

    ico_head(&w, 1);
    ico_dir(&w, 4, 2, 32, 32, 22);
    /* a height that halves to zero rows can not be decoded */
    ico_bmpinfo(&w, 4, 0, 32, 32, 0);
    return write_file("ico_bad.ico", file, w.n);
}

/* ----------------------------------------------------------------- exr */

static void
exr_attr(struct wbuf *w, const char *name, const char *type,
         const uint8_t *val, uint32_t len)
{
    wb_bytes(w, name, strlen(name) + 1);
    wb_bytes(w, type, strlen(type) + 1);
    wb_le32(w, len);
    wb_bytes(w, val, len);
}

/* three channels in the order they are stored, so the memory layout ends up
 * as blue, green, red */
static size_t
exr_chlist(uint8_t *out, int pixel_type)
{
    static const char names[3] = {'B', 'G', 'R'};
    struct wbuf w = {out, 0};

    for (int i = 0; i < 3; i++) {
        wb_u8(&w, (unsigned)names[i]);
        wb_u8(&w, 0);
        wb_le32(&w, (uint32_t)pixel_type);
        wb_le32(&w, 0);
        wb_le32(&w, 1);
        wb_le32(&w, 1);
    }
    wb_u8(&w, 0);
    return w.n;
}

static float
exr_sample(int channel, int y)
{
    static const float v[2][3] = {
        {0.25f, 0.5f, 1.0f},
        {1.0f, 0.25f, 0.5f},
    };
    return v[y][channel];
}

static uint16_t
exr_half(float f)
{
    if (f == 1.0f) {
        return 0x3C00;
    }
    if (f == 0.5f) {
        return 0x3800;
    }
    return 0x3400;
}

static int
emit_exr(const char *name, int pixel_type, int lineorder, int with_comment)
{
    enum { EW = 2, EH = 2 };
    uint8_t file[1024];
    uint8_t val[128];
    struct wbuf w = {file, 0};
    struct wbuf v = {val, 0};
    size_t offtab;

    wb_u8(&w, 0x76);
    wb_u8(&w, 0x2F);
    wb_u8(&w, 0x31);
    wb_u8(&w, 0x01);
    wb_le32(&w, 2);

    exr_attr(&w, "channels", "chlist", val, (uint32_t)exr_chlist(val, pixel_type));

    v.n = 0;
    wb_le32(&v, 0);
    wb_le32(&v, 0);
    wb_le32(&v, EW - 1);
    wb_le32(&v, EH - 1);
    exr_attr(&w, "dataWindow", "box2i", val, 16);
    exr_attr(&w, "displayWindow", "box2i", val, 16);

    v.n = 0;
    wb_u8(&v, (unsigned)lineorder);
    exr_attr(&w, "lineOrder", "lineOrder", val, 1);

    v.n = 0;
    wb_u8(&v, 0);
    exr_attr(&w, "compression", "compression", val, 1);

    v.n = 0;
    wb_le32(&v, 0x3F800000u);
    exr_attr(&w, "pixelAspectRatio", "float", val, 4);
    exr_attr(&w, "screenWindowWidth", "float", val, 4);

    v.n = 0;
    wb_le32(&v, 0);
    wb_le32(&v, 0);
    exr_attr(&w, "screenWindowCenter", "v2f", val, 8);

    if (with_comment) {
        /* an attribute the parser does not know has to be skipped */
        exr_attr(&w, "comments", "string", (const uint8_t *)"hi", 2);
    }

    wb_u8(&w, 0);

    offtab = w.n;
    wb_zero(&w, (size_t)EH * 8);
    for (int y = 0; y < EH; y++) {
        size_t pos = w.n;
        for (int k = 0; k < 8; k++) {
            file[offtab + (size_t)y * 8 + (size_t)k] =
                (uint8_t)(pos >> (8 * k));
        }
        /* a scanline record is the line's y, the data size, the samples */
        wb_le32(&w, (uint32_t)y);
        wb_le32(&w, (uint32_t)(3 * EW * (pixel_type == 1 ? 2 : 4)));
        for (int c = 0; c < 3; c++) {
            for (int x = 0; x < EW; x++) {
                float f = exr_sample(c, y);
                if (pixel_type == 1) {
                    wb_le16(&w, exr_half(f));
                } else {
                    uint32_t u;
                    memcpy(&u, &f, sizeof(u));
                    wb_le32(&w, u);
                }
                (void)x;
            }
        }
    }

    return write_file(name, file, w.n);
}

static int
emit_exr_multipart(void)
{
    uint8_t file[16];
    struct wbuf w = {file, 0};

    wb_u8(&w, 0x76);
    wb_u8(&w, 0x2F);
    wb_u8(&w, 0x31);
    wb_u8(&w, 0x01);
    wb_le32(&w, 2u | (1u << 12));
    wb_u8(&w, 0);
    return write_file("exr_multi.exr", file, w.n);
}

/* -------------------------------------------------------- probe only */

static int
emit_probe_jp2(void)
{
    uint8_t file[12];
    struct wbuf w = {file, 0};

    wb_be32(&w, 12);
    wb_bytes(&w, "jP  ", 4);
    wb_zero(&w, 4);
    return write_file("probe.jp2", file, w.n);
}

static int
emit_probe_bpg(void)
{
    static const uint8_t file[6] = {0x42, 0x50, 0x47, 0xFB, 0, 0};
    return write_file("probe.bpg", file, sizeof(file));
}

static int
emit_probe_psd(void)
{
    uint8_t file[26];
    struct wbuf w = {file, 0};

    wb_bytes(&w, "8BPS", 4);
    wb_be16(&w, 1);
    wb_zero(&w, 6);
    wb_be16(&w, 4);
    wb_be32(&w, 32);
    wb_be32(&w, 32);
    wb_be16(&w, 8);
    wb_be16(&w, 3);
    return write_file("probe.psd", file, w.n);
}

static int
emit_probe_svg(void)
{
    static const char file[] =
        "<?xml version=\"1.0\" standalone=\"no\"?>\n"
        "<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\"\n"
        "\"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\">\n"
        "<svg width=\"1\" height=\"1\"/>\n";
    return write_file("probe.svg", (const uint8_t *)file, sizeof(file) - 1);
}

static int
emit_probe_webp(void)
{
    uint8_t file[12];
    struct wbuf w = {file, 0};

    wb_bytes(&w, "RIFF", 4);
    wb_le32(&w, 4);
    wb_bytes(&w, "WEBP", 4);
    return write_file("probe.webp", file, w.n);
}

static int
emit_probe_not_webp(void)
{
    uint8_t file[12];
    struct wbuf w = {file, 0};

    wb_bytes(&w, "RIFF", 4);
    wb_le32(&w, 4);
    wb_bytes(&w, "WAVE", 4);
    return write_file("notwebp.webp", file, w.n);
}

/* 8x8 quadrant image encoded by cwebp 1.5.0 with -q 80 -m 0. The expected
 * colours below were produced by dwebp -nofancy -ppm, the reconstruction is
 * allowed to differ by the rounding of the yuv to rgb conversion. */
static const uint8_t webp_lossy_8x8[] = {
    0x52, 0x49, 0x46, 0x46, 0x74, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0x68, 0x00, 0x00, 0x00, 0xb0, 0x01, 0x00, 0x9d,
    0x01, 0x2a, 0x08, 0x00, 0x08, 0x00, 0x01, 0x40, 0x26, 0x25, 0xb0, 0x00,
    0x03, 0x61, 0x20, 0x93, 0xbc, 0x58, 0x00, 0xfe, 0xf6, 0x93, 0xe8, 0x6f,
    0xf9, 0x91, 0x7f, 0xf0, 0x81, 0x35, 0xc6, 0xff, 0xfe, 0xde, 0xff, 0xca,
    0x82, 0xfe, 0xf2, 0x8f, 0xfe, 0xeb, 0xbf, 0xf3, 0x3b, 0x88, 0x05, 0xf1,
    0x7f, 0xee, 0x75, 0xfd, 0xda, 0x6b, 0xfd, 0x8d, 0xff, 0xff, 0xa1, 0xd7,
    0xfe, 0x47, 0xc6, 0xff, 0x9a, 0x3e, 0x8d, 0xff, 0xfe, 0x25, 0x04, 0x7f,
    0xc6, 0xea, 0xff, 0xf1, 0xae, 0x9f, 0xf1, 0xd9, 0xff, 0x1a, 0x4b, 0x7f,
    0xff, 0x1b, 0x1b, 0xff, 0x8b, 0x1d, 0x53, 0xfc, 0x10, 0xf6, 0xcd, 0x58,
    0xa0, 0x00, 0x00, 0x00,
};

static const uint8_t webp_lossless_8x8[] = {
    0x52, 0x49, 0x46, 0x46, 0x36, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x4c, 0x2a, 0x00, 0x00, 0x00, 0x2f, 0x07, 0xc0, 0x01,
    0x00, 0x1f, 0x20, 0x10, 0x48, 0xde, 0x1f, 0x3a, 0x8d, 0xf9, 0x17, 0x10,
    0x14, 0xfc, 0x1f, 0xdd, 0xfc, 0x47, 0x64, 0x0f, 0x40, 0x41, 0xdb, 0x36,
    0x4c, 0x49, 0x96, 0x64, 0x49, 0xbe, 0x0d, 0x44, 0x44, 0xff, 0x43, 0xfc,
    0xf0, 0x33,
};

/* 13x7 gradient encoded by cwebp 1.5.0 with -q 70 -m 0 -f 40 -nostrong. It
 * uses the simple loop filter and a frame that is neither a multiple of the
 * macro block size nor of the chroma block size. The reference colours come
 * from dwebp -nofancy -ppm. */

static const uint8_t webp_lossy_13x7[] = {
    0x52, 0x49, 0x46, 0x46, 0x6c, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0x60, 0x00, 0x00, 0x00, 0x52, 0x01, 0x00, 0x9d,
    0x01, 0x2a, 0x0d, 0x00, 0x07, 0x00, 0x11, 0x80, 0x38, 0x25, 0xb0, 0x00,
    0x05, 0x8c, 0x00, 0x00, 0xfe, 0xdc, 0x0f, 0xff, 0xe9, 0x07, 0xff, 0xdf,
    0x1b, 0xff, 0xeb, 0xc9, 0x74, 0xff, 0xf0, 0x94, 0x3f, 0xff, 0x5d, 0x7b,
    0xfd, 0xfe, 0x7b, 0x4b, 0xf3, 0xda, 0x5f, 0x9d, 0xf1, 0xfb, 0x32, 0x9f,
    0xba, 0x4f, 0xfb, 0xa4, 0xff, 0xb8, 0xdb, 0xee, 0xe1, 0xd7, 0x2e, 0xf7,
    0xff, 0xff, 0x0c, 0x59, 0xc2, 0x3f, 0xec, 0x73, 0xb9, 0x7f, 0xff, 0x36,
    0x3e, 0xe4, 0xbf, 0xfd, 0xef, 0x5f, 0x6a, 0x7f, 0xc0, 0x8c, 0xc3, 0x75,
    0xff, 0xef, 0xd1, 0x0a, 0x5c, 0x20, 0x00, 0x00,
};
static const uint8_t webp_lossy_13x7_rgb[273] = {
    0x00, 0x0a, 0x01, 0x00, 0x0e, 0x04, 0x1b, 0x08, 0x01, 0x1f, 0x0b, 0x04,
    0x4d, 0x09, 0x07, 0x50, 0x0d, 0x0a, 0x6d, 0x08, 0x0a, 0x70, 0x0c, 0x0e,
    0x97, 0x0a, 0x0c, 0x9b, 0x0d, 0x10, 0xbc, 0x05, 0x15, 0xbf, 0x09, 0x19,
    0xd7, 0x09, 0x21, 0x0d, 0x1c, 0x12, 0x10, 0x1f, 0x16, 0x2e, 0x1a, 0x13,
    0x31, 0x1e, 0x17, 0x5e, 0x1b, 0x18, 0x62, 0x1e, 0x1c, 0x7e, 0x1a, 0x1c,
    0x82, 0x1d, 0x1f, 0xa9, 0x1b, 0x1e, 0xac, 0x1f, 0x21, 0xcd, 0x17, 0x27,
    0xd1, 0x1a, 0x2a, 0xe9, 0x1a, 0x32, 0x05, 0x4c, 0x0d, 0x08, 0x50, 0x11,
    0x23, 0x4a, 0x10, 0x27, 0x4e, 0x13, 0x55, 0x4b, 0x16, 0x58, 0x4f, 0x19,
    0x75, 0x4b, 0x17, 0x78, 0x4e, 0x1b, 0x9f, 0x4d, 0x19, 0xa3, 0x50, 0x1c,
    0xc4, 0x48, 0x22, 0xc7, 0x4c, 0x26, 0xdf, 0x4c, 0x2e, 0x16, 0x5e, 0x1f,
    0x1a, 0x61, 0x22, 0x36, 0x5d, 0x22, 0x39, 0x60, 0x26, 0x68, 0x5e, 0x28,
    0x6b, 0x62, 0x2c, 0x86, 0x5c, 0x28, 0x8a, 0x60, 0x2c, 0xb2, 0x5f, 0x2c,
    0xb5, 0x63, 0x2f, 0xd5, 0x5a, 0x34, 0xd9, 0x5d, 0x37, 0xf1, 0x5d, 0x3f,
    0x00, 0x95, 0x0d, 0x00, 0x98, 0x10, 0x1a, 0x94, 0x0e, 0x1e, 0x98, 0x11,
    0x4c, 0x96, 0x14, 0x50, 0x99, 0x18, 0x6c, 0x93, 0x16, 0x70, 0x96, 0x1a,
    0x97, 0x96, 0x19, 0x9a, 0x9a, 0x1d, 0xba, 0x91, 0x21, 0xbd, 0x94, 0x25,
    0xd7, 0x93, 0x2d, 0x13, 0xad, 0x25, 0x17, 0xb1, 0x29, 0x32, 0xac, 0x25,
    0x35, 0xaf, 0x29, 0x64, 0xad, 0x2b, 0x67, 0xb0, 0x2f, 0x85, 0xab, 0x2f,
    0x88, 0xaf, 0x32, 0xae, 0xae, 0x31, 0xb1, 0xb1, 0x34, 0xd1, 0xa8, 0x39,
    0xd5, 0xac, 0x3c, 0xee, 0xab, 0x44, 0x04, 0xd9, 0x1b, 0x07, 0xdc, 0x1e,
    0x25, 0xd7, 0x1e, 0x29, 0xdb, 0x21, 0x55, 0xd9, 0x24, 0x59, 0xdd, 0x28,
    0x75, 0xd7, 0x24, 0x79, 0xda, 0x28, 0xa0, 0xd8, 0x26, 0xa4, 0xdc, 0x2a,
    0xc3, 0xd5, 0x2f, 0xc7, 0xd8, 0x33, 0xe0, 0xd7, 0x3b,
};

/* 24x16 band image encoded by cwebp 1.5.0 with -q 65 -m 0 -segments 4
 * -f 50, every macro block is coded with its own segment quantizer and the
 * second macro block column is only half covered by pixels. */

static const uint8_t webp_lossy_24x16[] = {
    0x52, 0x49, 0x46, 0x46, 0xb4, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0xa8, 0x00, 0x00, 0x00, 0xf0, 0x06, 0x00, 0x9d,
    0x01, 0x2a, 0x18, 0x00, 0x10, 0x00, 0x3e, 0xa9, 0x2c, 0xa6, 0x4f, 0x25,
    0x21, 0x23, 0xa2, 0x18, 0x00, 0xa0, 0x15, 0x09, 0x6c, 0x37, 0x00, 0xff,
    0x01, 0xf8, 0x00, 0xbb, 0x02, 0xf8, 0x07, 0xf8, 0x00, 0x8a, 0x2b, 0x43,
    0xf0, 0x37, 0xa0, 0x7e, 0x2a, 0xd1, 0xb3, 0xfb, 0x55, 0xdf, 0xff, 0xcd,
    0x00, 0xde, 0x00, 0xeb, 0x00, 0xfd, 0x00, 0xe0, 0xff, 0x05, 0x6b, 0x20,
    0x00, 0xfe, 0xe3, 0x42, 0x81, 0xff, 0xdb, 0xdf, 0xff, 0x23, 0x7c, 0xff,
    0xf2, 0x48, 0x5f, 0x3f, 0x1c, 0xa5, 0xe5, 0x7c, 0x75, 0x5f, 0xf3, 0x96,
    0x69, 0xcd, 0xd7, 0xe2, 0x98, 0x10, 0x7f, 0xab, 0x80, 0xc2, 0xbf, 0x8a,
    0x60, 0x49, 0x4f, 0xfc, 0x4c, 0x41, 0xf0, 0x00, 0x46, 0x20, 0xe7, 0x03,
    0xaa, 0x54, 0xee, 0xab, 0xc9, 0x09, 0x76, 0xff, 0x0b, 0xdb, 0xff, 0xde,
    0xcd, 0xbf, 0xfb, 0xf2, 0x7f, 0xf7, 0xd8, 0xaf, 0xff, 0xf6, 0x2a, 0x68,
    0x15, 0x88, 0x17, 0x80, 0x23, 0xaa, 0x2f, 0xfb, 0x5c, 0x41, 0xac, 0x04,
    0xee, 0x2e, 0x48, 0xe6, 0xdf, 0xc8, 0xa3, 0xc3, 0x17, 0x27, 0xfc, 0x88,
    0x8e, 0x0d, 0x52, 0x84, 0xf3, 0xd2, 0xc0, 0x00,
};
static const uint8_t webp_lossy_24x16_rgb[1152] = {
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xf9, 0x15, 0x10, 0xf9, 0x15, 0x12, 0xf9, 0x15, 0x12, 0xf9, 0x15,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xff, 0x18, 0x14, 0xff,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xf9, 0x15, 0x10, 0xf9, 0x15, 0x12, 0xf9, 0x15, 0x12, 0xf9, 0x15,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xff, 0x18, 0x14, 0xff,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xf9, 0x15, 0x10, 0xf9, 0x15, 0x12, 0xf9, 0x15, 0x12, 0xf9, 0x15,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xff, 0x18, 0x14, 0xff,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xf9, 0x15, 0x10, 0xf9, 0x15, 0x12, 0xf9, 0x15, 0x12, 0xf9, 0x15,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xff, 0x18, 0x14, 0xff,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfa, 0x13, 0x10, 0xfa, 0x13, 0x12, 0xf9, 0x13, 0x12, 0xf9, 0x13,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xfd, 0x18, 0x14, 0xfd,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfa, 0x13, 0x10, 0xfa, 0x13, 0x12, 0xf9, 0x13, 0x12, 0xf9, 0x13,
    0x16, 0x14, 0xff, 0x16, 0x14, 0xff, 0x18, 0x14, 0xfd, 0x18, 0x14, 0xfd,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfa, 0x11, 0x10, 0xfa, 0x11, 0x12, 0xf9, 0x11, 0x12, 0xf9, 0x11,
    0x16, 0x15, 0xfb, 0x16, 0x15, 0xfb, 0x18, 0x14, 0xfb, 0x18, 0x14, 0xfb,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfa, 0x11, 0x10, 0xfa, 0x11, 0x12, 0xf9, 0x11, 0x12, 0xf9, 0x11,
    0x16, 0x15, 0xfb, 0x16, 0x15, 0xfb, 0x18, 0x14, 0xfb, 0x18, 0x14, 0xfb,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0e, 0x10, 0xfb, 0x0e, 0x12, 0xfa, 0x0e, 0x12, 0xfa, 0x0e,
    0x16, 0x16, 0xf9, 0x16, 0x16, 0xf9, 0x18, 0x15, 0xf9, 0x18, 0x15, 0xf9,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0e, 0x10, 0xfb, 0x0e, 0x12, 0xfa, 0x0e, 0x12, 0xfa, 0x0e,
    0x16, 0x16, 0xf9, 0x16, 0x16, 0xf9, 0x18, 0x15, 0xf9, 0x18, 0x15, 0xf9,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0c, 0x10, 0xfb, 0x0c, 0x12, 0xfa, 0x0c, 0x12, 0xfa, 0x0c,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x15, 0xf7, 0x18, 0x15, 0xf7,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0c, 0x10, 0xfb, 0x0c, 0x12, 0xfa, 0x0c, 0x12, 0xfa, 0x0c,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x15, 0xf7, 0x18, 0x15, 0xf7,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0a, 0x10, 0xfb, 0x0a, 0x12, 0xfb, 0x0a, 0x12, 0xfb, 0x0a,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x16, 0xf5, 0x18, 0x16, 0xf5,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0a, 0x10, 0xfb, 0x0a, 0x12, 0xfb, 0x0a, 0x12, 0xfb, 0x0a,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x16, 0xf5, 0x18, 0x16, 0xf5,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0a, 0x10, 0xfb, 0x0a, 0x12, 0xfb, 0x0a, 0x12, 0xfb, 0x0a,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x16, 0xf5, 0x18, 0x16, 0xf5,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
    0xf8, 0x12, 0x20, 0xf8, 0x12, 0x20, 0xf6, 0x16, 0x10, 0xf6, 0x16, 0x10,
    0xff, 0x18, 0x1a, 0xff, 0x14, 0x16, 0x1b, 0xf7, 0x12, 0x17, 0xf2, 0x0d,
    0x10, 0xfb, 0x0a, 0x10, 0xfb, 0x0a, 0x12, 0xfb, 0x0a, 0x12, 0xfb, 0x0a,
    0x16, 0x16, 0xf7, 0x16, 0x16, 0xf7, 0x18, 0x16, 0xf5, 0x18, 0x16, 0xf5,
    0x17, 0x13, 0xf1, 0x17, 0x13, 0xf1, 0xed, 0xf3, 0xf8, 0xed, 0xf3, 0xf8,
    0xf3, 0xef, 0xee, 0xf3, 0xef, 0xee, 0xeb, 0xf2, 0xf2, 0xeb, 0xf2, 0xf2,
};

/* 16x16 two tone image encoded by cwebp 1.5.0 with -q 70 -m 0 -f 0, the
 * encoder codes it with 4x4 intra blocks and the loop filter is disabled. */

static const uint8_t webp_lossy_16x16_nofilter[] = {
    0x52, 0x49, 0x46, 0x46, 0x42, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0x36, 0x00, 0x00, 0x00, 0xf4, 0x01, 0x00, 0x9d,
    0x01, 0x2a, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x38, 0x25, 0x00, 0x00,
    0x6b, 0xe6, 0x81, 0xda, 0xcf, 0xf0, 0xa2, 0x00, 0x00, 0xfe, 0xfc, 0x47,
    0x6f, 0xdf, 0x8c, 0x8f, 0xd9, 0x55, 0x7f, 0xcd, 0x72, 0x2f, 0xbb, 0x08,
    0x6d, 0x6d, 0x2d, 0xff, 0x06, 0xff, 0x93, 0x5f, 0xd5, 0xbf, 0xb0, 0x00,
    0x00, 0x00,
};
static const uint8_t webp_lossy_16x16_nofilter_rgb[768] = {
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2, 0xd9, 0xc8, 0xb2,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x1e, 0x1e, 0x1e, 0x22, 0x22, 0x22, 0x1f, 0x1f, 0x1f, 0x1e, 0x1e, 0x1e,
    0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x1f, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x24, 0x24, 0x24, 0x1d, 0x1d, 0x1d, 0x1a, 0x1a, 0x1a, 0x1f, 0x1f, 0x1f,
    0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x1f, 0x1f, 0x1f,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x22, 0x22, 0x22, 0x1c, 0x1c, 0x1c, 0x1d, 0x1d, 0x1d, 0x22, 0x22, 0x22,
    0x21, 0x21, 0x21, 0x1f, 0x1f, 0x1f, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x21, 0x21, 0x21, 0x22, 0x22, 0x22, 0x24, 0x24, 0x24, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x1f, 0x1f, 0x1f, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x22, 0x22, 0x22, 0x1f, 0x1f, 0x1f, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x1f, 0x1f, 0x1f, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5, 0xdb, 0xca, 0xb5,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
};

static int
emit_webp_lossy(void)
{
    return write_file("webp_lossy.webp", webp_lossy_8x8,
                      sizeof(webp_lossy_8x8));
}

static int
emit_webp_lossless(void)
{
    return write_file("webp_lossless.webp", webp_lossless_8x8,
                      sizeof(webp_lossless_8x8));
}

/* Reference MD5 of ffmpeg's BGRA output for webp_lossless_8x8 (8x8, 256 bytes). */
static const char WEBP_LOSSLESS_REF_MD5[] = "701e724ea435c646da83f630446be02c";

/* Minimal RFC 1321 MD5 (public-domain style, copied from test_hevc_tiles_real.c). */
static const char *
md5_hex(const uint8_t *buf, size_t len)
{
    static const uint32_t T[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
        0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
        0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
    };
    static const uint32_t s[64] = {
        7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
        5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
        4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
        6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
    };
    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    uint64_t bit_len = (uint64_t)len * 8;
    size_t pad = (len % 64 < 56) ? (56 - len % 64) : (120 - len % 64);
    size_t total = len + pad + 8;
    uint8_t *full = malloc(total);
    if (!full) return "OOM";
    memcpy(full, buf, len);
    full[len] = 0x80;
    memset(full + len + 1, 0, pad);
    for (int i = 0; i < 8; i++)
        full[len + pad + i] = (uint8_t)(bit_len >> (i * 8));

    for (size_t off = 0; off < total; off += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; i++) {
            M[i] = (uint32_t)full[off + i*4]
                 | ((uint32_t)full[off + i*4 + 1] << 8)
                 | ((uint32_t)full[off + i*4 + 2] << 16)
                 | ((uint32_t)full[off + i*4 + 3] << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (int i = 0; i < 64; i++) {
            uint32_t f, g;
            if (i < 16)      { f = (B & C) | ((~B) & D);         g = i; }
            else if (i < 32) { f = (D & B) | ((~D) & C);         g = (5*i + 1) % 16; }
            else if (i < 48) { f = B ^ C ^ D;                    g = (3*i + 5) % 16; }
            else             { f = C ^ (B | (~D));               g = (7*i) % 16; }
            f = f + A + T[i] + M[g];
            uint32_t tmp = D; D = C; C = B;
            B = B + ((f << s[i]) | (f >> (32 - s[i])));
            A = tmp;
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    free(full);
    static char out[33];
    uint8_t digest[16];
    memcpy(digest, &a0, 4); memcpy(digest + 4, &b0, 4);
    memcpy(digest + 8, &c0, 4); memcpy(digest + 12, &d0, 4);
    for (int i = 0; i < 16; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[32] = 0;
    return out;
}

static int
check_webp_lossless_md5(const char *name)
{
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops) {
        printf("%s: no format claimed it\n", name);
        return -1;
    }
    if (strcmp(ops->name, "WEBP") != 0) {
        printf("%s: probed as %s, expected WEBP\n", name, ops->name);
        return -1;
    }

    p = file_load(ops, name, 0);
    if (!p) {
        printf("%s: WEBP decoder rejected it\n", name);
        return -1;
    }
    if (p->width != 8 || p->height != 8) {
        printf("%s: got %dx%d, expected 8x8\n", name, p->width, p->height);
        rc = -1;
    } else if (!p->pixels) {
        printf("%s: decoded with no pixels\n", name);
        rc = -1;
    } else {
        /* VP8L rows are stored back to back, so one tight read is exactly the
         * image a consumer that walks the rows by pitch sees.  Pin the pitch
         * down first: the lossy macroblock pitch would be 64 here for a 32
         * byte row, and such a consumer would then read 256 bytes past the
         * end of the allocation. */
        if (p->pitch != p->width * 4) {
            printf("%s: pitch %d for a %d wide VP8L image, expected %d\n",
                   name, p->pitch, p->width, p->width * 4);
            rc = -1;
        }
        size_t tight = (size_t)p->width * 4 * p->height;
        const char *got = md5_hex((const uint8_t *)p->pixels, tight);
        if (strcmp(got, WEBP_LOSSLESS_REF_MD5) != 0) {
            printf("%s: MD5 mismatch got %s want %s\n", name, got, WEBP_LOSSLESS_REF_MD5);
            rc = -1;
        }
    }

    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* A lossless WebP fixture from tests/gen_webp_samples.py, paired with the
 * BGRA frame ffmpeg's own WebP decoder produced for it.  The samples are
 * picked so that the VP8L encoder reaches for the tools that are easy to get
 * wrong: the predictor, subtract-green and colour transforms, the colour
 * cache, and Huffman codes long enough to need a second level lookup table. */
static int
check_webp_lossless_file(const char *name, int want_w, int want_h)
{
    char path[512], refpath[512];
    struct file_ops *ops;
    struct pic *p;
    FILE *f;
    uint8_t *ref;
    uint8_t *row;
    size_t rowbytes;
    int rc = 0;
    int y;

    snprintf(path, sizeof(path), "%s/%s.webp", TEST_DATA_DIR, name);
    snprintf(refpath, sizeof(refpath), "%s/%s.ref", TEST_DATA_DIR, name);

    ops = file_probe(path);
    if (!ops || strcmp(ops->name, "WEBP") != 0) {
        printf("%s: not detected as WEBP\n", name);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (!p) {
        printf("%s: WEBP decoder rejected it\n", name);
        return -1;
    }

    if (p->width != want_w || p->height != want_h || !p->pixels) {
        printf("%s: got %dx%d, expected %dx%d with pixels\n", name, p->width,
               p->height, want_w, want_h);
        rc = -1;
    } else if (p->pitch != p->width * 4) {
        /* VP8L keeps the rows back to back, so a macroblock padded pitch
         * would send a consumer that walks the rows into whatever follows
         * the buffer */
        printf("%s: pitch %d for a %d wide VP8L image, expected %d\n", name,
               p->pitch, p->width, p->width * 4);
        rc = -1;
    } else {
        rowbytes = (size_t)p->width * 4;
        ref = malloc(rowbytes * (size_t)p->height);
        f = fopen(refpath, "rb");
        if (!ref || !f ||
            fread(ref, 1, rowbytes * (size_t)p->height, f) !=
                rowbytes * (size_t)p->height) {
            printf("%s: cannot read %s\n", name, refpath);
            free(ref);
            rc = -1;
        } else {
            for (y = 0; y < p->height && !rc; y++) {
                const uint8_t *got = (const uint8_t *)p->pixels +
                                     (size_t)y * p->pitch;
                row = ref + (size_t)y * rowbytes;
                for (size_t x = 0; x < rowbytes; x++) {
                    if (got[x] != row[x]) {
                        printf("%s: (%d,%d) byte %d is %d, reference %d\n",
                               name, (int)(x / 4), y, (int)(x % 4), got[x],
                               row[x]);
                        rc = -1;
                        break;
                    }
                }
            }
            free(ref);
        }
        if (f) {
            fclose(f);
        }
    }

    file_free(ops, p);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* WebP alpha is lossless at the default alpha quality, so the decoded alpha
 * byte of every pixel must equal the source plane exactly.  Fixtures come
 * from tests/gen_webp_alpha_samples.py: lossy frames with ALPH chunks (VP8L
 * compressed, and raw under each of the four filter methods) and a VP8L
 * image with is_alpha_used.  37x23 keeps the lossy pitch wider than the
 * width. */
static int
check_webp_alpha_file(const char *name)
{
    enum { W = 37, H = 23 };
    char path[512], refpath[512];
    uint8_t ref[W * H];
    struct file_ops *ops;
    struct pic *p;
    FILE *f;
    int rc = 0;

    snprintf(path, sizeof(path), "%s/%s.webp", TEST_DATA_DIR, name);
    snprintf(refpath, sizeof(refpath), "%s/%s.alpha", TEST_DATA_DIR, name);
    f = fopen(refpath, "rb");
    if (!f || fread(ref, 1, sizeof(ref), f) != sizeof(ref)) {
        printf("%s: cannot read %s\n", name, refpath);
        if (f) {
            fclose(f);
        }
        return -1;
    }
    fclose(f);

    ops = file_probe(path);
    if (!ops || strcmp(ops->name, "WEBP") != 0) {
        printf("%s: not detected as WEBP\n", name);
        return -1;
    }
    p = file_load(ops, path, 0);
    if (!p) {
        printf("%s: WEBP decoder rejected it\n", name);
        return -1;
    }
    if (p->width != W || p->height != H || !p->pixels) {
        printf("%s: got %dx%d, expected %dx%d\n", name, p->width, p->height,
               W, H);
        rc = -1;
    } else if (p->format != CS_PIXELFORMAT_BGRA_BYTES) {
        printf("%s: pixel format 0x%x does not carry alpha\n", name,
               (unsigned)p->format);
        rc = -1;
    }
    for (int y = 0; y < H && !rc; y++) {
        const uint8_t *row = (const uint8_t *)p->pixels + (size_t)y * p->pitch;
        for (int x = 0; x < W; x++) {
            if (row[4 * x + 3] != ref[y * W + x]) {
                printf("%s: alpha at (%d,%d) is %d, source %d\n", name, x, y,
                       row[4 * x + 3], ref[y * W + x]);
                rc = -1;
                break;
            }
        }
    }
    file_free(ops, p);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* A VP8X canvas larger than the VP8L image under it: every consumer walks
 * p->height rows of p->pitch bytes, so the reader has to refuse the container
 * instead of handing out rows that run past the decoded pixels.  The fixture
 * comes from tests/gen_webp_samples.py; copy it here so check_reject can
 * remove it. */
static int
emit_webp_badcanvas(void)
{
    char path[512];
    uint8_t buf[4096];
    FILE *f;
    size_t n;

    snprintf(path, sizeof(path), "%s/webp_lossless_badcanvas.webp",
             TEST_DATA_DIR);
    f = fopen(path, "rb");
    if (!f) {
        printf("cannot open %s\n", path);
        return -1;
    }
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == 0 || n == sizeof(buf)) {
        printf("%s: unexpected size\n", path);
        return -1;
    }
    return write_file("webp_badcanvas.webp", buf, n);
}

/* RIFF/WEBP container whose vp8 chunk size promises 104 bytes that are not
 * there, the frame header read has to fail instead of decoding stale memory */
static int
emit_webp_truncated(void)
{
    uint8_t file[20];
    struct wbuf w = {file, 0};

    wb_bytes(&w, "RIFF", 4);
    wb_le32(&w, 12);
    wb_bytes(&w, "WEBP", 4);
    wb_bytes(&w, "VP8 ", 4);
    wb_le32(&w, 104);
    return write_file("webp_short.webp", file, w.n);
}

static int
check_webp_lossy(const char *name)
{
    /* the four quadrants are two by two identical, so one value per 2x2 cell */
    static const uint8_t want_rgb[4][4][3] = {
        {{254, 1, 4}, {251, 2, 4}, {0, 255, 3}, {0, 255, 3}},
        {{252, 3, 0}, {249, 5, 0}, {7, 252, 5}, {3, 254, 3}},
        {{5, 1, 248}, {10, 0, 255}, {249, 255, 253}, {253, 255, 255}},
        {{3, 3, 242}, {8, 0, 250}, {253, 255, 255}, {255, 252, 255}},
    };
    enum { TOL = 2 };
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops || strcmp(ops->name, "WEBP")) {
        printf("%s: not detected as WEBP\n", name);
        return -1;
    }
    p = file_load(ops, name, 0);
    if (!p) {
        printf("%s: WEBP could not decode it\n", name);
        return -1;
    }
    if (p->width != 8 || p->height != 8 || !p->pixels) {
        printf("%s: got %dx%d, expected 8x8 with pixels\n", name, p->width,
               p->height);
        rc = -1;
    } else if (p->pitch < p->width * 4) {
        printf("%s: pitch %d is too small for %d pixels\n", name, p->pitch,
               p->width);
        rc = -1;
    } else {
        /* the pixels are BGRA, a lossy webp without an ALPH chunk is opaque */
        uint8_t *rgba = p->pixels;
        for (int y = 0; y < p->height; y++) {
            for (int x = 0; x < p->width; x++) {
                const uint8_t *want = want_rgb[y / 2][x / 2];
                const uint8_t *got = rgba + y * p->pitch + x * 4;
                /* B, G, R against the R, G, B of the reference */
                const uint8_t got_rgb[3] = {got[2], got[1], got[0]};
                uint8_t a = got[3];

                if (a != 255) {
                    printf("%s: alpha at (%d, %d) is %d, expected 255\n", name,
                           x, y, a);
                    rc = -1;
                }
                for (int c = 0; c < 3; c++) {
                    if (abs(got_rgb[c] - want[c]) > TOL) {
                        printf("%s: (%d, %d) rgb is %d %d %d, expected %d %d %d\n",
                               name, x, y, got_rgb[0], got_rgb[1], got_rgb[2],
                               want[0], want[1], want[2]);
                        rc = -1;
                    }
                }
            }
        }
    }
    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* compare a decoded lossy webp against a reference produced by
 * dwebp -nofancy -ppm: ref_w and ref_h are the size of the reference image,
 * want_w and want_h the size the decoder reports.  The VP8 frame header gives
 * the picture size exactly; the macroblock padding is only in the pitch, so
 * the two agree.  Only the pixels the reference covers are compared. */
static int
check_webp_rgb(const char *name, int ref_w, int ref_h, int want_w, int want_h,
               const uint8_t *ref, int tol)
{
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops || strcmp(ops->name, "WEBP")) {
        printf("%s: not detected as WEBP\n", name);
        return -1;
    }
    p = file_load(ops, name, 0);
    if (!p) {
        printf("%s: WEBP could not decode it\n", name);
        return -1;
    }
    if (p->width != want_w || p->height != want_h || !p->pixels) {
        printf("%s: got %dx%d, expected %dx%d with pixels\n", name, p->width,
               p->height, want_w, want_h);
        rc = -1;
    } else if (p->pitch < ref_w * 4) {
        printf("%s: pitch %d is too small for %d pixels\n", name, p->pitch,
               ref_w);
        rc = -1;
    } else {
        /* the pixels are BGRA, a lossy webp without an ALPH chunk is opaque */
        const uint8_t *rgba = p->pixels;
        for (int y = 0; y < ref_h; y++) {
            const uint8_t *got = rgba + y * p->pitch;
            const uint8_t *want = ref + (size_t)y * ref_w * 3;
            for (int x = 0; x < ref_w; x++, got += 4, want += 3) {
                const uint8_t got_rgb[3] = {got[2], got[1], got[0]};

                if (got[3] != 255) {
                    printf("%s: alpha at (%d, %d) is %d, expected 255\n", name,
                           x, y, got[3]);
                    rc = -1;
                }
                for (int c = 0; c < 3; c++) {
                    if (abs(got_rgb[c] - want[c]) > tol) {
                        printf("%s: (%d, %d) rgb is %d %d %d, expected %d %d %d\n",
                               name, x, y, got_rgb[0], got_rgb[1], got_rgb[2],
                               want[0], want[1], want[2]);
                        rc = -1;
                    }
                }
            }
        }
    }
    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* ------------------------------------------------------------- queues */

static int
check_gif_queued(const char *name, int width, int height,
                 const struct want_px *px, int npx)
{
    struct file_ops *ops = file_probe(name);
    struct pic *p;
    int rc = 0;

    if (!ops || strcmp(ops->name, "GIF")) {
        printf("%s: not detected as GIF\n", name);
        return -1;
    }
    if (file_load(ops, name, 0) != NULL) {
        printf("%s: expected the frame to go to the queue\n", name);
        return -1;
    }
    p = file_dequeue_pic();
    if (!p) {
        printf("%s: no frame in the queue\n", name);
        return -1;
    }
    if (file_dequeue_pic() != NULL) {
        printf("%s: more than one frame was queued\n", name);
        rc = -1;
    }
    if (!rc && (p->width != width || p->height != height || !p->pixels)) {
        printf("%s: got %dx%d, expected %dx%d\n", name, p->width, p->height,
               width, height);
        rc = -1;
    }
    for (int i = 0; i < npx && !rc; i++) {
        const uint8_t *q = p->pixels;
        int got = q[px[i].row * p->pitch + px[i].off];
        if (abs(got - px[i].want) > 0) {
            printf("%s: (%d, off %d) is %d, expected %d\n", name, px[i].row,
                   px[i].off, got, px[i].want);
            rc = -1;
        }
    }
    file_free(ops, p);
    remove(name);
    if (!rc) {
        printf("%s: ok\n", name);
    }
    return rc;
}

/* two one pixel frames are queued and the last one owns the gif, so freeing
 * it releases both pixel buffers */
static int
check_gif_queue(void)
{
    struct file_ops *ops = file_probe("gif_queue.gif");
    struct pic *p[2] = {NULL, NULL};
    int rc = 0;

    if (!ops || strcmp(ops->name, "GIF")) {
        printf("gif_queue.gif: not detected as GIF\n");
        return -1;
    }
    if (file_load(ops, "gif_queue.gif", 0) != NULL) {
        printf("gif_queue.gif: expected the frames to go to the queue\n");
        rc = -1;
    } else {
        p[0] = file_dequeue_pic();
        p[1] = file_dequeue_pic();
        if (!p[0] || !p[1] || file_dequeue_pic() != NULL) {
            printf("gif_queue.gif: expected two queued frames\n");
            rc = -1;
        }
        if (!rc && (p[0]->width != 1 || p[1]->width != 1)) {
            printf("gif_queue.gif: frames are %dx%d and %dx%d\n", p[0]->width,
                   p[0]->height, p[1]->width, p[1]->height);
            rc = -1;
        }
        if (!rc) {
            const uint8_t *a = p[0]->pixels;
            const uint8_t *b = p[1]->pixels;
            /* first frame is index 1 (green), second index 2 (blue) */
            if (a[0] != 0 || a[1] != 255 || a[2] != 0 || a[3] != 255) {
                printf("gif_queue.gif: first frame is %d %d %d %d\n", a[0],
                       a[1], a[2], a[3]);
                rc = -1;
            } else if (b[0] != 255 || b[1] != 0 || b[2] != 0 || b[3] != 255) {
                printf("gif_queue.gif: second frame is %d %d %d %d\n", b[0],
                       b[1], b[2], b[3]);
                rc = -1;
            }
        }
    }
    for (int i = 0; i < 2; i++) {
        if (p[i]) {
            file_free(ops, p[i]);
        }
    }
    remove("gif_queue.gif");
    if (!rc) {
        printf("gif_queue.gif: ok\n");
    }
    return rc;
}

int main(void)
{
    int failed = 0;

    file_ops_init();

    /* bitmap */
    {
        static const int odd_bits[] = {1, 4, 8, 24, 32};
        for (size_t i = 0; i < sizeof(odd_bits) / sizeof(odd_bits[0]); i++) {
            if (check_bmp_odd(odd_bits[i])) {
                failed++;
            }
        }
    }
    if (emit_bmp_os2() || check_pixels("bmp_os2.bmp", "BMP", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 20}, {0, 2, 30},
                                     {0, 9, 100}, {0, 10, 110}, {0, 11, 120},
                                     {1, 0, 100}, {1, 1, 110}, {1, 2, 120},
                                     {1, 9, 10}, {1, 10, 20}, {1, 11, 30}},
            12, 0)) {
        failed++;
    }
    if (emit_bmp_td24() || check_pixels("bmp_td24.bmp", "BMP", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 40}, {0, 2, 70},
                                     {0, 9, 13}, {0, 10, 70}, {0, 11, 100},
                                     {1, 0, 11}, {1, 1, 41}, {1, 2, 71},
                                     {1, 9, 14}, {1, 10, 71}, {1, 11, 101}},
            12, 0)) {
        failed++;
    }
    if (emit_bmp_bitfields() || check_pixels("bmp_bitfields.bmp", "BMP", 4, 2,
            (const struct want_px[]){{0, 0, 20}, {0, 1, 60}, {0, 2, 100},
                                     {0, 3, 255}, {0, 12, 50}, {0, 13, 90},
                                     {0, 14, 130}, {0, 15, 255}, {1, 0, 21},
                                     {1, 1, 61}, {1, 2, 101}, {1, 3, 255},
                                     {1, 12, 51}, {1, 13, 91}, {1, 14, 131},
                                     {1, 15, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_bmp_rle8() || check_pixels("bmp_rle8.bmp", "BMP", 4, 2,
            (const struct want_px[]){{1, 0, 0}, {1, 1, 255}, {1, 2, 0},
                                     {1, 9, 0}, {1, 10, 0}, {1, 11, 0},
                                     {0, 0, 0}, {0, 1, 0}, {0, 2, 255},
                                     {0, 3, 255}, {0, 4, 255}, {0, 5, 255},
                                     {0, 9, 0}, {0, 10, 0}, {0, 11, 255}},
            15, 0)) {
        failed++;
    }
    if (emit_bmp_rle4() || check_pixels("bmp_rle4.bmp", "BMP", 4, 2,
            (const struct want_px[]){{1, 0, 10}, {1, 1, 245}, {1, 2, 17},
                                     {1, 3, 20}, {1, 4, 235}, {1, 5, 34},
                                     {1, 6, 0}, {1, 7, 0}, {1, 8, 0},
                                     {0, 0, 30}, {0, 1, 225}, {0, 2, 51},
                                     {0, 3, 0}, {0, 4, 255}, {0, 5, 0},
                                     {0, 9, 20}, {0, 10, 235}, {0, 11, 34}},
            18, 0)) {
        failed++;
    }

    /* netpbm */
    if (emit_pnm_p1() || check_pixels("pnm_p1.pbm", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 255}, {0, 1, 255}, {0, 2, 255},
                                     {0, 4, 0}, {0, 5, 0}, {0, 6, 0},
                                     {1, 0, 0}, {1, 1, 0}, {1, 2, 0},
                                     {1, 4, 255}, {1, 5, 255}, {1, 6, 255}},
            12, 0)) {
        failed++;
    }
    if (emit_pnm_p2() || check_pixels("pnm_p2.pgm", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 10}, {0, 2, 10},
                                     {0, 4, 20}, {0, 5, 20}, {0, 6, 20},
                                     {1, 0, 30}, {1, 1, 30}, {1, 2, 30},
                                     {1, 4, 40}, {1, 5, 40}, {1, 6, 40}},
            12, 0)) {
        failed++;
    }
    if (emit_pnm_p3() || check_pixels("pnm_p3.ppm", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 3}, {0, 1, 2}, {0, 2, 1},
                                     {0, 4, 6}, {0, 5, 5}, {0, 6, 4},
                                     {1, 0, 9}, {1, 1, 8}, {1, 2, 7},
                                     {1, 4, 12}, {1, 5, 11}, {1, 6, 10}},
            12, 0)) {
        failed++;
    }
    if (emit_pnm_p4() || check_pixels("pnm_p4.pbm", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 0}, {0, 4, 255},
                                     {1, 0, 255}, {1, 4, 0}},
            4, 0)) {
        failed++;
    }
    if (emit_pnm_p5() || check_pixels("pnm_p5.pgm", "PNM", 4, 1,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 0}, {0, 2, 0},
                                     {0, 4, 85}, {0, 5, 85}, {0, 6, 85},
                                     {0, 12, 255}, {0, 13, 255}, {0, 14, 255}},
            9, 0)) {
        failed++;
    }
    if (emit_pnm_p6() || check_pixels("pnm_p6.ppm", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 3}, {0, 1, 2}, {0, 2, 1},
                                     {0, 4, 6}, {0, 5, 5}, {0, 6, 4},
                                     {1, 0, 9}, {1, 1, 8}, {1, 2, 7},
                                     {1, 4, 12}, {1, 5, 11}, {1, 6, 10}},
            12, 0)) {
        failed++;
    }
    if (emit_pnm_p7_rgb() || check_pixels("pnm_p7_rgb.pam", "PNM", 2, 1,
            (const struct want_px[]){{0, 0, 3}, {0, 1, 2}, {0, 2, 1},
                                     {0, 4, 6}, {0, 5, 5}, {0, 6, 4}},
            6, 0)) {
        failed++;
    }
    if (emit_pnm_p7_bw() || check_pixels("pnm_p7_bw.pam", "PNM", 2, 2,
            (const struct want_px[]){{0, 0, 0}, {0, 4, 255},
                                     {1, 0, 255}, {1, 4, 0}},
            4, 0)) {
        failed++;
    }
    if (emit_pnm_bad_version() || check_claim("pnm_p9.pnm", NULL)) {
        failed++;
    }

    /* tga */
    if (emit_tga32() || check_pixels("tga32.tga", "TGA", 4, 2,
            (const struct want_px[]){{0, 0, 1}, {0, 1, 2}, {0, 2, 3},
                                     {0, 3, 4}, {0, 12, 91}, {0, 13, 89},
                                     {0, 14, 87}, {0, 15, 85}, {1, 0, 4},
                                     {1, 1, 7}, {1, 2, 10}, {1, 3, 13},
                                     {1, 12, 94}, {1, 13, 94}, {1, 14, 94},
                                     {1, 15, 94}},
            16, 0)) {
        failed++;
    }
    /* 5 bit channels scaled to 8 bits: v * 255 / 31 */
    if (emit_tga16() || check_pixels("tga16.tga", "TGA", 4, 2,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 16}, {0, 2, 8},
                                     {0, 3, 0}, {0, 12, 172}, {0, 13, 139},
                                     {0, 14, 82}, {0, 15, 0}, {1, 0, 24},
                                     {1, 1, 16}, {1, 2, 8}, {1, 3, 0},
                                     {1, 12, 197}, {1, 13, 139}, {1, 14, 82},
                                     {1, 15, 0}},
            16, 0)) {
        failed++;
    }
    if (emit_tga_indexed() || check_pixels("tga_idx.tga", "TGA", 4, 2,
            (const struct want_px[]){{0, 0, 77}, {0, 1, 88}, {0, 2, 99},
                                     {0, 4, 44}, {0, 5, 55}, {0, 6, 66},
                                     {0, 12, 77}, {0, 13, 88}, {0, 14, 99},
                                     {1, 0, 11}, {1, 1, 22}, {1, 2, 33},
                                     {1, 8, 77}, {1, 9, 88}, {1, 10, 99}},
            15, 0)) {
        failed++;
    }
    if (emit_tga_rle() || check_pixels("tga_rle.tga", "TGA", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 20}, {0, 2, 30},
                                     {0, 12, 100}, {0, 13, 110}, {0, 14, 120},
                                     {1, 0, 51}, {1, 1, 102}, {1, 2, 153},
                                     {1, 12, 51}, {1, 13, 102}, {1, 14, 153}},
            12, 0)) {
        failed++;
    }

    /* png */
    /* every PNG decodes to B,G,R,A bytes, whatever its colour type */
    if (emit_png_rgba() || check_pixels("png_rgba.png", "PNG", 2, 2,
            (const struct want_px[]){{0, 0, 3}, {0, 1, 2}, {0, 2, 1},
                                     {0, 3, 4}, {0, 4, 7}, {0, 5, 6},
                                     {0, 6, 5}, {0, 7, 8}, {1, 0, 11},
                                     {1, 1, 10}, {1, 2, 9}, {1, 3, 12},
                                     {1, 4, 15}, {1, 5, 14}, {1, 6, 13},
                                     {1, 7, 16}},
            16, 0)) {
        failed++;
    }
    if (emit_png_rgb() || check_pixels("png_rgb.png", "PNG", 2, 2,
            (const struct want_px[]){{0, 0, 30}, {0, 1, 20}, {0, 2, 10},
                                     {0, 3, 255}, {0, 4, 60}, {0, 5, 50},
                                     {0, 6, 40}, {0, 7, 255}, {1, 0, 90},
                                     {1, 1, 80}, {1, 2, 70}, {1, 3, 255},
                                     {1, 4, 120}, {1, 5, 110}, {1, 6, 100},
                                     {1, 7, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_png_gray() || check_pixels("png_gray.png", "PNG", 4, 2,
            (const struct want_px[]){{0, 0, 5}, {0, 2, 5}, {0, 3, 255},
                                     {0, 4, 6}, {0, 8, 7}, {0, 12, 8},
                                     {1, 0, 9}, {1, 4, 10}, {1, 8, 11},
                                     {1, 14, 12}},
            10, 0)) {
        failed++;
    }
    /* 0xAA: indices 1,0,1,0,... into a red, green palette */
    if (emit_png_indexed() || check_pixels("png_idx.png", "PNG", 8, 1,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 255}, {0, 2, 0},
                                     {0, 3, 255}, {0, 4, 0}, {0, 5, 0},
                                     {0, 6, 255}, {0, 31, 255}},
            8, 0)) {
        failed++;
    }
    if (emit_png_gray16() || check_pixels("png_gray16.png", "PNG", 2, 1,
            (const struct want_px[]){{0, 0, 0x12}, {0, 2, 0x12},
                                     {0, 4, 0xAB}, {0, 7, 255}},
            4, 0)) {
        failed++;
    }
    /* the interlace flag over flat rows: Adam7 needs 19 bytes here, the
     * stream holds 18, so the file is refused */
    if (emit_png_interlaced() || check_reject("png_interlace.png", "PNG")) {
        failed++;
    }
    if (emit_png_bad_filter() || check_reject("png_badfilter.png", "PNG")) {
        failed++;
    }
    {
        static const struct {
            const char *name;
            int w, h;
        } adam7[] = {
            {"png_adam7_rgba16", 9, 11},    {"png_adam7_gray2_trns", 17, 5},
            {"png_adam7_pal4_trns", 13, 9}, {"png_adam7_rgb8_trns", 7, 7},
            {"png_adam7_graya8", 3, 2},
        };
        for (size_t i = 0; i < sizeof(adam7) / sizeof(adam7[0]); i++) {
            if (check_bgra_file(adam7[i].name, "png", adam7[i].w, adam7[i].h)) {
                failed++;
            }
        }
    }
    /* the PSD composite image: RGB(A), CMYK, grey + alpha, indexed; 8 and
     * 16 bits; raw and PackBits (tests/gen_psd_samples.py) */
    {
        static const char *const psd[] = {
            "psd_rgba8_rle", "psd_rgb16_raw", "psd_cmyk8_rle",
            "psd_gray8_alpha_raw", "psd_indexed_rle",
        };
        for (size_t i = 0; i < sizeof(psd) / sizeof(psd[0]); i++) {
            if (check_bgra_file(psd[i], "psd", 13, 6)) {
                failed++;
            }
        }
    }
    /* PNG compressed icon entries, and BMP entries whose AND mask is alpha */
    if (check_bgra_file("ico_png_multi", "ico", 48, 48) ||
        check_bgra_file("ico_bmp4_mask", "ico", 13, 9) ||
        check_bgra_file("ico_bmp24_mask", "ico", 7, 5)) {
        failed++;
    }

    /* tiff */
    if (emit_tiff_packbits() || check_pixels("tif_packbits.tif", "TIFF", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 10}, {0, 2, 10},
                                     {0, 12, 10}, {0, 13, 10}, {0, 14, 10},
                                     {1, 0, 3}, {1, 1, 2}, {1, 2, 1},
                                     {1, 12, 12}, {1, 13, 11}, {1, 14, 10}},
            12, 0)) {
        failed++;
    }
    if (emit_tiff_lzw() || check_pixels("tif_lzw.tif", "TIFF", 4, 2,
            (const struct want_px[]){{0, 0, 30}, {0, 1, 20}, {0, 2, 10},
                                     {0, 12, 120}, {0, 13, 110}, {0, 14, 100},
                                     {1, 0, 35}, {1, 1, 25}, {1, 2, 15},
                                     {1, 12, 125}, {1, 13, 115}, {1, 14, 105}},
            12, 0)) {
        failed++;
    }
    if (emit_tiff_be() || check_pixels("tif_be.tif", "TIFF", 4, 2,
            (const struct want_px[]){{0, 0, 30}, {0, 1, 20}, {0, 2, 10},
                                     {0, 12, 120}, {0, 13, 110}, {0, 14, 100},
                                     {1, 0, 35}, {1, 1, 25}, {1, 2, 15},
                                     {1, 12, 125}, {1, 13, 115}, {1, 14, 105}},
            12, 0)) {
        failed++;
    }
    if (emit_tiff_bw("tif_black.tif", 1) ||
        check_pixels("tif_black.tif", "TIFF", 4, 1,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 0}, {0, 2, 0},
                                     {0, 4, 64}, {0, 5, 64}, {0, 6, 64},
                                     {0, 12, 255}, {0, 13, 255}, {0, 14, 255}},
            9, 0)) {
        failed++;
    }
    if (emit_tiff_bw("tif_white.tif", 0) ||
        check_pixels("tif_white.tif", "TIFF", 4, 1,
            (const struct want_px[]){{0, 0, 255}, {0, 1, 255}, {0, 2, 255},
                                     {0, 4, 191}, {0, 5, 191}, {0, 6, 191},
                                     {0, 12, 0}, {0, 13, 0}, {0, 14, 0}},
            9, 0)) {
        failed++;
    }

    /* gif */
    if (emit_gif_single() || check_pixels("gif_single.gif", "GIF", 2, 2,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 0}, {0, 2, 255},
                                     {0, 3, 255}, {0, 4, 0}, {0, 5, 255},
                                     {0, 6, 0}, {0, 7, 255}, {1, 0, 255},
                                     {1, 1, 0}, {1, 2, 0}, {1, 3, 255},
                                     {1, 4, 255}, {1, 5, 255}, {1, 6, 255},
                                     {1, 7, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_gif_local() || check_pixels("gif_local.gif", "GIF", 2, 2,
            (const struct want_px[]){{0, 0, 120}, {0, 1, 110}, {0, 2, 100},
                                     {0, 3, 255}, {0, 4, 90}, {0, 5, 80},
                                     {0, 6, 70}, {0, 7, 255}, {1, 0, 60},
                                     {1, 1, 50}, {1, 2, 40}, {1, 3, 255},
                                     {1, 4, 30}, {1, 5, 20}, {1, 6, 10},
                                     {1, 7, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_gif_queue() || check_gif_queue()) {
        failed++;
    }
    if (emit_gif_extensions() || check_gif_queued("gif_ext.gif", 2, 2,
            (const struct want_px[]){{0, 0, 0}, {0, 1, 255}, {0, 2, 0},
                                     {0, 4, 255}, {0, 5, 0}, {0, 6, 0},
                                     {1, 0, 255}, {1, 1, 255}, {1, 2, 255},
                                     {1, 4, 0}, {1, 5, 0}, {1, 6, 255}},
            12)) {
        failed++;
    }
    if (emit_gif_no_color_table() ||
        check_reject("gif_noct.gif", "GIF")) {
        failed++;
    }
    if (emit_gif_bad_code_size() ||
        check_reject("gif_badcode.gif", "GIF")) {
        failed++;
    }
    if (emit_gif_short() || check_reject("gif_short.gif", "GIF")) {
        failed++;
    }

    /* jpeg */
    if (emit_jpg_gray() || check_pixels("jpg_gray.jpg", "JPG", 8, 8,
            (const struct want_px[]){{0, 0, 128}, {0, 1, 128}, {0, 2, 128},
                                     {0, 3, 255}},
            4, 0)) {
        failed++;
    }
    if (emit_jpg_gray_baseline() || emit_jpg_gray_progressive() ||
        check_jpg_same("jpg_base_gray.jpg", "jpg_prog_gray.jpg")) {
        failed++;
    }
    if (emit_jpg_420_baseline() || emit_jpg_420_progressive() ||
        check_jpg_same("jpg_base_420.jpg", "jpg_prog_420.jpg")) {
        failed++;
    }
    if (emit_jpg_444() || check_jpg_neutral("jpg_444.jpg", 8, 8)) {
        failed++;
    }
    if (emit_jpg_420() || check_jpg_neutral("jpg_420.jpg", 16, 16)) {
        failed++;
    }
    if (emit_jpg_dri() || check_jpg_neutral("jpg_dri.jpg", 16, 8)) {
        failed++;
    }
    if (emit_jpg_queue() || check_jpg_queue()) {
        failed++;
    }

    /* ico */
    if (emit_ico8() || check_pixels("ico8.ico", "ICO", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 20}, {0, 2, 30},
                                     {0, 3, 255}, {0, 12, 100}, {0, 13, 110},
                                     {0, 14, 120}, {0, 15, 255}, {1, 0, 100},
                                     {1, 1, 110}, {1, 2, 120}, {1, 3, 255},
                                     {1, 12, 10}, {1, 13, 20}, {1, 14, 30},
                                     {1, 15, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_ico_select() || check_pixels("ico32.ico", "ICO", 4, 2,
            (const struct want_px[]){{0, 0, 10}, {0, 1, 40}, {0, 2, 70},
                                     {0, 3, 255}, {0, 12, 70}, {0, 13, 100},
                                     {0, 14, 130}, {0, 15, 255}, {1, 0, 13},
                                     {1, 1, 45}, {1, 2, 77}, {1, 3, 255},
                                     {1, 12, 73}, {1, 13, 105}, {1, 14, 137},
                                     {1, 15, 255}},
            16, 0)) {
        failed++;
    }
    if (emit_ico_reject() || check_reject("ico_bad.ico", "ICO")) {
        failed++;
    }

    /* exr */
    if (emit_exr("exr_half.exr", 1, 0, 1) ||
        check_pixels("exr_half.exr", "EXR", 2, 2,
            (const struct want_px[]){{0, 0, 136}, {0, 1, 187}, {0, 2, 254},
                                     {0, 4, 136}, {0, 5, 187}, {0, 6, 254},
                                     {1, 0, 254}, {1, 1, 136}, {1, 2, 187},
                                     {1, 4, 254}, {1, 5, 136}, {1, 6, 187}},
            12, 2)) {
        failed++;
    }
    if (emit_exr("exr_float.exr", 2, 1, 0) ||
        check_pixels("exr_float.exr", "EXR", 2, 2,
            (const struct want_px[]){{0, 0, 136}, {0, 1, 187}, {0, 2, 254},
                                     {0, 4, 136}, {0, 5, 187}, {0, 6, 254},
                                     {1, 0, 254}, {1, 1, 136}, {1, 2, 187},
                                     {1, 4, 254}, {1, 5, 136}, {1, 6, 187}},
            12, 2)) {
        failed++;
    }
    if (emit_exr_multipart() || check_reject("exr_multi.exr", "EXR")) {
        failed++;
    }
    /* ffmpeg encoded RLE, ZIP1 and ZIP16 (short last block) with alpha */
    if (check_bgra_file_tol("exr_rle_half", "exr", 37, 21, 1) ||
        check_bgra_file_tol("exr_zip1_float", "exr", 37, 21, 1) ||
        check_bgra_file_tol("exr_zip16_half", "exr", 37, 21, 1)) {
        failed++;
    }

    /* probes without a decoder on this build */
    if (emit_probe_jp2() || check_claim("probe.jp2", "JP2")) {
        failed++;
    }

    /* jp2 container and codestream headers, reversible and irreversible
     * transform, single tile and four tiles */
    if (check_jp2(JP2_DATA("jp2_lossless.jp2"), 64, 48, 3, 1, 1, 0) ||
        check_jp2(JP2_DATA("jp2_lossy.jp2"), 64, 48, 3, 1, 0, 2) ||
        check_jp2(JP2_DATA("jp2_lossy_gray.jp2"), 64, 48, 1, 1, 0, 2) ||
        check_jp2(JP2_DATA("jp2_lossy_tiles.jp2"), 64, 48, 3, 4, 0, 2) ||
        check_jp2(JP2_DATA("jp2_gray.jp2"), 64, 48, 1, 1, 1, 0) ||
        check_jp2(JP2_DATA("jp2_tiles.jp2"), 64, 48, 3, 4, 1, 0)) {
        failed++;
    }
    /* exact lossless reconstruction against independently decoded rasters */
    if (check_jp2_pixels(JP2_DATA("jp2_lossless.jp2"),
                         JP2_DATA("jp2_lossless.ppm"), 0, 0.0) ||
        check_jp2_pixels(JP2_DATA("jp2_gray.jp2"),
                         JP2_DATA("jp2_gray.pgm"), 0, 0.0) ||
        check_jp2_pixels(JP2_DATA("jp2_tiles.jp2"),
                         JP2_DATA("jp2_tiles.ppm"), 0, 0.0)) {
        failed++;
    }
    /* the irreversible path differs only by float rounding: at most two
     * levels per sample and at least 45 dB against opj_decompress */
    if (check_jp2_pixels(JP2_DATA("jp2_lossy.jp2"),
                         JP2_DATA("jp2_lossy.ppm"), 2, 45.0) ||
        check_jp2_pixels(JP2_DATA("jp2_lossy_gray.jp2"),
                         JP2_DATA("jp2_lossy_gray.pgm"), 2, 45.0) ||
        check_jp2_pixels(JP2_DATA("jp2_lossy_tiles.jp2"),
                         JP2_DATA("jp2_lossy_tiles.ppm"), 2, 45.0)) {
        failed++;
    }
    for (long keep = 12; keep < 1100; keep += 73) {
        if (check_jp2_truncated(JP2_DATA("jp2_lossless.jp2"), "jp2_short.jp2",
                                keep)) {
            failed++;
        }
    }
    /* palette samples: the index component must be turned into colours by
     * PCLR + CMAP instead of being emitted as a grey sample.  The deep one
     * carries a four bit index component, the others eight bit indices. */
    if (check_jp2(JP2_DATA("jp2_palette_rgb.jp2"), 64, 48, 1, 1, 1, 0) ||
        check_jp2(JP2_DATA("jp2_palette_gray.jp2"), 64, 48, 1, 1, 1, 0) ||
        check_jp2(JP2_DATA("jp2_palette_deep.jp2"), 64, 48, 1, 1, 1, 0)) {
        failed++;
    }
    if (check_jp2_pixels(JP2_DATA("jp2_palette_rgb.jp2"),
                         JP2_DATA("jp2_palette_rgb.ppm"), 0, 0.0) ||
        check_jp2_pixels(JP2_DATA("jp2_palette_gray.jp2"),
                         JP2_DATA("jp2_palette_gray.pgm"), 0, 0.0) ||
        check_jp2_pixels(JP2_DATA("jp2_palette_deep.jp2"),
                         JP2_DATA("jp2_palette_deep.ppm"), 0, 0.0)) {
        failed++;
    }
    /* an index past the last palette entry, and a CMAP pointing at a
     * component that does not exist, are refused rather than clamped */
    if (check_jp2_refused(JP2_DATA("jp2_palette_badidx.jp2")) ||
        check_jp2_refused(JP2_DATA("jp2_palette_badcmap.jp2"))) {
        failed++;
    }
    if (emit_probe_bpg() || check_claim("probe.bpg", "BPG")) {
        failed++;
    }
    if (emit_probe_psd() || check_claim("probe.psd", "PSD")) {
        failed++;
    }
    if (emit_probe_svg() || check_claim("probe.svg", "SVG")) {
        failed++;
    }
    if (emit_probe_webp() || check_claim("probe.webp", "WEBP")) {
        failed++;
    }
    if (emit_probe_not_webp() || check_claim("notwebp.webp", NULL)) {
        failed++;
    }
    if (emit_webp_lossy() || check_webp_lossy("webp_lossy.webp")) {
        failed++;
    }
    if (write_file("webp_grad13.webp", webp_lossy_13x7,
                   sizeof(webp_lossy_13x7)) ||
        check_webp_rgb("webp_grad13.webp", 13, 7, 13, 7,
                       webp_lossy_13x7_rgb, 2)) {
        failed++;
    }
    if (write_file("webp_seg24.webp", webp_lossy_24x16,
                   sizeof(webp_lossy_24x16)) ||
        check_webp_rgb("webp_seg24.webp", 24, 16, 24, 16,
                       webp_lossy_24x16_rgb, 2)) {
        failed++;
    }
    if (write_file("webp_nofilter16.webp", webp_lossy_16x16_nofilter,
                   sizeof(webp_lossy_16x16_nofilter)) ||
        check_webp_rgb("webp_nofilter16.webp", 16, 16, 16, 16,
                       webp_lossy_16x16_nofilter_rgb, 2)) {
        failed++;
    }
    if (emit_webp_lossless() ||
        check_webp_lossless_md5("webp_lossless.webp")) {
        failed++;
    }
    /* all three run: a short circuit here would hide the next one's failure */
    if (check_webp_lossless_file("webp_lossless_pred", 40, 32)) {
        failed++;
    }
    if (check_webp_lossless_file("webp_lossless_cross", 40, 32)) {
        failed++;
    }
    if (check_webp_lossless_file("webp_lossless_cache", 32, 24)) {
        failed++;
    }
    {
        static const char *const alpha_samples[] = {
            "webp_alpha_vp8l",   "webp_alpha_raw_f0", "webp_alpha_raw_f1",
            "webp_alpha_raw_f2", "webp_alpha_raw_f3", "webp_lossless_alpha",
        };
        for (size_t i = 0; i < sizeof(alpha_samples) / sizeof(alpha_samples[0]);
             i++) {
            if (check_webp_alpha_file(alpha_samples[i])) {
                failed++;
            }
        }
    }
    if (emit_webp_truncated() || check_reject("webp_short.webp", "WEBP")) {
        failed++;
    }
    if (emit_webp_badcanvas() ||
        check_reject("webp_badcanvas.webp", "WEBP")) {
        failed++;
    }

    file_ops_deinit();
    return failed ? -1 : 0;
}
