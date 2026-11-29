#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

#include "colorspace.h"
#include "mfile.h"
#include "file.h"
#include "psd.h"
#include "vlog.h"
#include "utils.h"

VLOG_REGISTER(psd, INFO)

static int
PSD_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    struct psd_file_header h;
    int len = fread(&h, sizeof(h), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    h.version = SWAP(h.version);

    if ((!strncmp((char *)&h.signature, "8BPS", 4)) && (h.version == 1)) {
        return 0;
    }
    return -EINVAL;
}

static void PSD_free(struct pic* p);

/* The composite (merged) image is what a viewer shows, and the only part
 * this loader decodes.  File layout (Adobe PSD spec, version 1):
 *   26 byte header, then three length prefixed sections
 *   colour mode data (the 768 byte palette of an indexed image),
 *   image resources and layer and mask information, which are skipped,
 *   then the image data: a compression word (0 raw, 1 PackBits) and every
 *   channel as a plane, row by row, a PackBits image first listing the
 *   byte count of each row of each channel. */

static uint32_t
psd_be32(const uint8_t *b)
{
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

/* expand one PackBits row; returns 0 when it filled dst exactly */
static int
psd_unpackbits(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen)
{
    size_t i = 0, j = 0;
    while (i < srclen && j < dstlen) {
        int8_t n = (int8_t)src[i++];
        if (n >= 0) {
            size_t run = (size_t)n + 1;
            if (run > srclen - i || run > dstlen - j) {
                return -1;
            }
            memcpy(dst + j, src + i, run);
            i += run;
            j += run;
        } else if (n != -128) {
            size_t run = (size_t)(1 - n);
            if (i >= srclen || run > dstlen - j) {
                return -1;
            }
            memset(dst + j, src[i++], run);
            j += run;
        }
    }
    return j == dstlen ? 0 : -1;
}

/* Read every channel's plane at its own bit depth into planes, one byte per
 * sample (16 bit samples keep their high byte, bitmap pixels become 0/255) */
static int
psd_read_planes(PSD *s, FILE *f, uint64_t left, uint8_t *planes, int nchan)
{
    uint32_t w = s->h.width, h = s->h.height;
    size_t row = s->h.depth == 1 ? (w + 7) / 8 : (size_t)w * (s->h.depth / 8);
    uint8_t *buf = malloc(row);
    uint16_t *counts = NULL;
    int rc = -1;

    if (!buf) {
        return -1;
    }
    if (s->compression == 1) {
        /* one big endian 16 bit byte count per row of every channel */
        size_t n = (size_t)s->h.chan_num * h;
        if (n * 2 > left) {
            goto out;
        }
        counts = malloc(n * sizeof(uint16_t));
        if (!counts) {
            goto out;
        }
        for (size_t i = 0; i < n; i++) {
            uint8_t c2[2];
            if (fread(c2, 2, 1, f) != 1) {
                goto out;
            }
            counts[i] = (uint16_t)(c2[0] << 8 | c2[1]);
        }
    }
    uint8_t *packed = s->compression == 1 ? malloc(65536) : NULL;
    if (s->compression == 1 && !packed) {
        goto out;
    }
    for (int c = 0; c < nchan; c++) {
        for (uint32_t y = 0; y < h; y++) {
            if (s->compression == 1) {
                uint16_t n = counts[(size_t)c * h + y];
                if (fread(packed, 1, n, f) != n ||
                    psd_unpackbits(packed, n, buf, row) < 0) {
                    free(packed);
                    goto out;
                }
            } else if (fread(buf, row, 1, f) != 1) {
                free(packed);
                goto out;
            }
            uint8_t *dst = planes + ((size_t)c * h + y) * w;
            for (uint32_t x = 0; x < w; x++) {
                if (s->h.depth == 1) {
                    /* bitmap: a set bit is black */
                    dst[x] = (buf[x >> 3] >> (7 - (x & 7))) & 1 ? 0 : 255;
                } else {
                    dst[x] = buf[(size_t)x * (s->h.depth / 8)];
                }
            }
        }
    }
    free(packed);
    rc = 0;
out:
    free(counts);
    free(buf);
    return rc;
}

static struct pic* 
PSD_load(const char* filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    struct pic * p = pic_alloc(sizeof(PSD));
    PSD * s = p->pic;
    uint8_t hdr[26], len4[4];
    uint8_t *planes = NULL;

    fseek(f, 0, SEEK_END);
    uint64_t file_size = (uint64_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fread(hdr, sizeof(hdr), 1, f) != 1) {
        goto fail;
    }
    memcpy(&s->h.signature, hdr, 4);
    s->h.version = (uint16_t)(hdr[4] << 8 | hdr[5]);
    s->h.chan_num = (uint16_t)(hdr[12] << 8 | hdr[13]);
    s->h.height = psd_be32(hdr + 14);
    s->h.width = psd_be32(hdr + 18);
    s->h.depth = (uint16_t)(hdr[22] << 8 | hdr[23]);
    s->h.mode = (uint16_t)(hdr[24] << 8 | hdr[25]);

    /* the modes with a direct colour mapping: bitmap, grey, indexed, RGB,
     * CMYK; 1, 8 or 16 bits; 30000 is the largest PSD dimension */
    int mode = s->h.mode, depth = s->h.depth, nchan = s->h.chan_num;
    int need = mode == 3 ? 3 : mode == 4 ? 4 : 1;
    if (s->h.version != 1 || s->h.width == 0 || s->h.height == 0 ||
        s->h.width > 30000 || s->h.height > 30000 ||
        (uint64_t)s->h.width * s->h.height > (1u << 28) ||
        nchan < need || nchan > 56 ||
        !(mode == 0 || mode == 1 || mode == 2 || mode == 3 || mode == 4) ||
        (mode == 0 ? depth != 1 : mode == 2 ? depth != 8 : (depth != 8 && depth != 16))) {
        VERR(psd, "unsupported PSD %ux%u, mode %d, depth %d, %d channels",
             s->h.width, s->h.height, mode, depth, nchan);
        goto fail;
    }

    /* colour mode data: the palette of an indexed image, otherwise skipped */
    if (fread(len4, 4, 1, f) != 1) {
        goto fail;
    }
    s->color.length = psd_be32(len4);
    if (s->color.length > file_size - (uint64_t)ftell(f) ||
        (mode == 2 && s->color.length != 768)) {
        goto fail;
    }
    if (mode == 2) {
        s->color.data = malloc(768);
        if (!s->color.data || fread(s->color.data, 768, 1, f) != 1) {
            goto fail;
        }
    } else {
        fseek(f, (long)s->color.length, SEEK_CUR);
    }
    /* image resources, then layer and mask information */
    for (int sect = 0; sect < 2; sect++) {
        if (fread(len4, 4, 1, f) != 1) {
            goto fail;
        }
        uint32_t len = psd_be32(len4);
        if (len > file_size - (uint64_t)ftell(f)) {
            goto fail;
        }
        if (sect == 0) {
            s->res.length = len;
        } else {
            s->layer.length = len;
        }
        fseek(f, (long)len, SEEK_CUR);
    }
    uint8_t c2[2];
    if (fread(c2, 2, 1, f) != 1) {
        goto fail;
    }
    s->compression = (uint16_t)(c2[0] << 8 | c2[1]);
    if (s->compression > 1) {
        VERR(psd, "composite compression %d (ZIP) not supported", s->compression);
        goto fail;
    }

    /* colour from the first channels, an extra one is alpha (merged
     * transparency) for grey and RGB */
    int use = need + ((mode == 1 || mode == 3) && nchan > need ? 1 : 0);
    size_t npx = (size_t)s->h.width * s->h.height;
    planes = malloc(npx * use);
    s->data = malloc(npx * 4);
    if (!planes || !s->data ||
        psd_read_planes(s, f, file_size - (uint64_t)ftell(f), planes, use) < 0) {
        VERR(psd, "composite image data is short or damaged");
        goto fail;
    }
    for (size_t i = 0; i < npx; i++) {
        uint8_t *d = s->data + i * 4;
        const uint8_t *c0 = planes + i;
        d[3] = 0xFF;
        switch (mode) {
        case 0:
        case 1:
            d[0] = d[1] = d[2] = c0[0];
            break;
        case 2: {
            /* the palette is 256 reds, then 256 greens, then 256 blues */
            uint8_t k = c0[0];
            d[2] = s->color.data[k];
            d[1] = s->color.data[256 + k];
            d[0] = s->color.data[512 + k];
            break;
        }
        case 3:
            d[2] = c0[0];
            d[1] = c0[npx];
            d[0] = c0[2 * npx];
            break;
        case 4: {
            /* PSD stores CMYK inverted (255 is no ink), so each channel
             * times the black one gives the light left over */
            unsigned k = c0[3 * npx];
            d[2] = (uint8_t)((c0[0] * k + 127) / 255);
            d[1] = (uint8_t)((c0[npx] * k + 127) / 255);
            d[0] = (uint8_t)((c0[2 * npx] * k + 127) / 255);
            break;
        }
        default:
            break;
        }
        if (use > need) {
            d[3] = c0[(size_t)need * npx];
        }
    }
    free(planes);
    fclose(f);
    p->width = (int)s->h.width;
    p->height = (int)s->h.height;
    p->depth = 32;
    p->pitch = p->width * 4;
    p->format = CS_PIXELFORMAT_BGRA_BYTES;
    p->pixels = s->data;
    return p;

fail:
    free(planes);
    fclose(f);
    PSD_free(p);
    return NULL;
}

static void 
PSD_free(struct pic* p)
{
    PSD * s = (PSD *)p->pic;
    free(s->data);
    free(s->color.data);
    pic_free(p);
}


static void 
PSD_info(FILE* f, struct pic* p)
{
    PSD * s = (PSD *)p->pic;
    static const char *const modes[] = {"bitmap", "greyscale", "indexed", "RGB",
                                        "CMYK"};
    fprintf(f, "PSD file format:\n");
    fprintf(f, "-------------------------------------\n");
    fprintf(f, "\twidth %u, height %u\n", s->h.width, s->h.height);
    fprintf(f, "\tdepth %d, channels %d, mode %s\n", s->h.depth, s->h.chan_num,
            s->h.mode < 5 ? modes[s->h.mode] : "other");
    fprintf(f, "\tcolour mode data %u, image resources %u, layers %u bytes\n",
            s->color.length, s->res.length, s->layer.length);
    fprintf(f, "\tcomposite compression %s\n", s->compression ? "PackBits" : "raw");
}

/* PackBits one row: runs of three or more equal bytes as a repeat
 * (-(n - 1), byte), the rest as literals (n - 1, bytes); both at most 128.
 * Returns the bytes written; out needs n + (n + 127) / 128. */
static size_t
psd_packbits(const uint8_t *in, size_t n, uint8_t *out)
{
    size_t i = 0, o = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 128 && in[i + run] == in[i]) {
            run++;
        }
        if (run >= 3) {
            out[o++] = (uint8_t)(257 - run);
            out[o++] = in[i];
            i += run;
            continue;
        }
        /* literal: up to where three equal bytes start */
        size_t len = 0;
        while (i + len < n && len < 128 &&
               !(i + len + 2 < n && in[i + len] == in[i + len + 1] &&
                 in[i + len] == in[i + len + 2])) {
            len++;
        }
        out[o++] = (uint8_t)(len - 1);
        memcpy(out + o, in + i, len);
        o += len;
        i += len;
    }
    return o;
}

static void
psd_put_be(uint8_t *d, uint32_t v, int bytes)
{
    for (int i = bytes - 1; i >= 0; i--, v >>= 8) {
        d[i] = (uint8_t)v;
    }
}

/* Write a version 1, 8 bit RGB PSD.  An opaque picture is flat: the
 * composite image only, empty colour mode data, image resources and layer
 * sections.  A translucent one adds a fourth composite channel holding
 * straight alpha and one layer carrying the same pixels (see below).
 * Channels are stored as planes, PackBits compressed unless that comes
 * out larger than raw. */
static void
PSD_encode(struct pic *p, const char *fname)
{
    if (p->width <= 0 || p->height <= 0 || p->width > 30000 || p->height > 30000) {
        VERR(psd, "%dx%d: PSD pictures are at most 30000x30000", p->width,
             p->height);
        return;
    }
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(psd, "cannot encode pixel format 0x%x", (unsigned)p->format);
        return;
    }
    size_t w = (size_t)p->width, h = (size_t)p->height, npx = w * h;
    int nchan = 3;
    for (size_t i = 0; i < npx; i++) {
        if (bgra[4 * i + 3] != 0xFF) {
            nchan = 4;
            break;
        }
    }
    size_t nrows = (size_t)nchan * h;
    size_t row_cap = w + (w + 127) / 128;
    uint8_t *planes = malloc(npx * nchan);
    uint8_t *packed = malloc(nrows * row_cap);
    uint8_t *counts = malloc(nrows * 2);
    FILE *f = NULL;
    if (!planes || !packed || !counts) {
        VERR(psd, "out of memory for %zux%zu", w, h);
        goto out;
    }
    /* R, G, B(, A) planes from B,G,R,A pixels */
    static const int from[4] = {2, 1, 0, 3};
    for (int c = 0; c < nchan; c++) {
        for (size_t i = 0; i < npx; i++) {
            planes[c * npx + i] = bgra[4 * i + from[c]];
        }
    }
    size_t packed_len = 0, chan_packed[4] = {0};
    for (size_t r = 0; r < nrows; r++) {
        size_t n = psd_packbits(planes + r * w, w, packed + packed_len);
        psd_put_be(counts + r * 2, (uint32_t)n, 2);
        packed_len += n;
        chan_packed[r / h] += n;
    }
    int rle = packed_len + nrows * 2 < npx * nchan;

    uint8_t hdr[26 + 2 * 4];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "8BPS", 4);
    psd_put_be(hdr + 4, 1, 2);               /* version */
    psd_put_be(hdr + 12, (uint32_t)nchan, 2);
    psd_put_be(hdr + 14, (uint32_t)h, 4);
    psd_put_be(hdr + 18, (uint32_t)w, 4);
    psd_put_be(hdr + 22, 8, 2);              /* bits per channel */
    psd_put_be(hdr + 24, COLOR_MODE_RGB, 2);
    /* then empty colour mode data and image resources (lengths of 0) */

    /* A translucent picture also gets a layer section holding one layer,
     * the picture itself with its transparency as channel -1, and a layer
     * count of -1: the negative count tells Photoshop that the first alpha
     * channel of the composite is the merged transparency, so both a layer
     * aware reader and one that only reads the composite see alpha. */
    static const int order[4] = {3, 0, 1, 2};    /* ids -1, 0, 1, 2 */
    uint8_t rec[74];
    size_t chan_len[4] = {0}, info_len = 0;
    if (nchan == 4) {
        memset(rec, 0, sizeof(rec));
        psd_put_be(rec + 8, (uint32_t)h, 4);     /* top, left, bottom, right */
        psd_put_be(rec + 12, (uint32_t)w, 4);
        psd_put_be(rec + 16, 4, 2);
        info_len = 2 + sizeof(rec);
        for (int i = 0; i < 4; i++) {
            int c = order[i];
            chan_len[i] = 2 + (rle ? h * 2 + chan_packed[c] : npx);
            if (chan_len[i] > UINT32_MAX || info_len > UINT32_MAX - chan_len[i]) {
                VERR(psd, "%zux%zu is too large for a layer", w, h);
                goto out;
            }
            psd_put_be(rec + 18 + i * 6, (uint32_t)(c == 3 ? 0xFFFF : c), 2);
            psd_put_be(rec + 20 + i * 6, (uint32_t)chan_len[i], 4);
            info_len += chan_len[i];
        }
        memcpy(rec + 42, "8BIMnorm", 8);         /* blend mode: normal */
        rec[50] = 255;                           /* opacity */
        rec[52] = 0x08;   /* flags: visible, bit 4 (unused) is meaningful */
        psd_put_be(rec + 54, 16, 4);    /* extra: mask, blending, name */
        /* rec + 58: empty mask data and blending ranges (lengths of 0) */
        rec[66] = 7;                    /* the name, padded to 4 bytes */
        memcpy(rec + 67, "Layer 0", 7);
        info_len += info_len & 1;       /* padded to an even length */
        if (info_len > UINT32_MAX - 8) {
            VERR(psd, "%zux%zu is too large for a layer", w, h);
            goto out;
        }
    }

    f = fopen(fname, "wb");
    if (!f) {
        VERR(psd, "cannot write %s", fname);
        goto out;
    }
    int ok = fwrite(hdr, sizeof(hdr), 1, f) == 1;
    uint8_t word[4];
    if (nchan == 4) {
        /* layer and mask section: layer info, then an empty global mask */
        psd_put_be(word, (uint32_t)(4 + info_len + 4), 4);
        ok = ok && fwrite(word, 4, 1, f) == 1;
        psd_put_be(word, (uint32_t)info_len, 4);
        ok = ok && fwrite(word, 4, 1, f) == 1;
        psd_put_be(word, 0xFFFF, 2);             /* -1 layers */
        ok = ok && fwrite(word, 2, 1, f) == 1 &&
             fwrite(rec, sizeof(rec), 1, f) == 1;
        size_t written = 2 + sizeof(rec);
        for (int i = 0; ok && i < 4; i++) {
            int c = order[i];
            psd_put_be(word, rle ? 1 : 0, 2);
            ok = fwrite(word, 2, 1, f) == 1;
            if (ok && rle) {
                size_t off = 0;
                for (int k = 0; k < c; k++) {
                    off += chan_packed[k];
                }
                ok = fwrite(counts + (size_t)c * h * 2, h * 2, 1, f) == 1 &&
                     fwrite(packed + off, chan_packed[c], 1, f) == 1;
            } else if (ok) {
                ok = fwrite(planes + (size_t)c * npx, npx, 1, f) == 1;
            }
            written += chan_len[i];
        }
        memset(word, 0, sizeof(word));
        if (ok && written < info_len) {
            ok = fwrite(word, info_len - written, 1, f) == 1;
        }
        ok = ok && fwrite(word, 4, 1, f) == 1;   /* global layer mask */
    } else {
        memset(word, 0, sizeof(word));
        ok = ok && fwrite(word, 4, 1, f) == 1;   /* no layer section */
    }
    psd_put_be(word, rle ? 1 : 0, 2);
    ok = ok && fwrite(word, 2, 1, f) == 1;
    if (ok && rle) {
        ok = fwrite(counts, nrows * 2, 1, f) == 1 &&
             fwrite(packed, packed_len, 1, f) == 1;
    } else if (ok) {
        ok = fwrite(planes, npx * nchan, 1, f) == 1;
    }
    if (!file_encode_finish(f, fname, ok)) {
        VERR(psd, "short write to %s", fname);
    }
out:
    free(planes);
    free(packed);
    free(counts);
    free(bgra);
}

static struct file_ops psd_ops = {
    .name = "PSD",
    .probe = PSD_probe,
    .load = PSD_load,
    .free = PSD_free,
    .info = PSD_info,
    .encode = PSD_encode,
};

void PSD_init(void)
{
    file_ops_register(&psd_ops);
}
