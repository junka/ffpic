#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>

#include "colorspace.h"
#include "mfile.h"
#include "exr.h"
#include "file.h"
#include "vlog.h"
#include "utils.h"

VLOG_REGISTER(exr, INFO)

static int 
EXR_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    uint32_t magic;
    FFREAD(&magic, sizeof(magic), 1, f);

    if (SWAP(magic) == 0x762f3101) {
        return 0;
    }

    return -EINVAL;
}

#include "deflate.h"

/* Bounded NUL terminated string: returns its length, or -1 when it does not
 * end within cap bytes (attribute names are at most 255 with long names) */
static int
exr_read_str(FILE *f, char *str, int cap)
{
    for (int i = 0; i < cap; i++) {
        int c = fgetc(f);
        if (c == EOF) {
            return -1;
        }
        str[i] = (char)c;
        if (c == '\0') {
            return i;
        }
    }
    return -1;
}

static int
exr_type_size(uint32_t type)
{
    return type == 1 ? 2 : (type == 0 || type == 2) ? 4 : 0;   /* half; uint, float */
}

/* chlist: (name, int32 type, uint8 pLinear, 3 reserved, int32 xSampling,
 * int32 ySampling)*, then a NUL */
static int
exr_read_chlist(EXR *e, FILE *f, uint32_t size)
{
    long end = ftell(f) + (long)size;
    while (ftell(f) < end - 1) {
        char name[256];
        uint8_t rec[16];
        int n = exr_read_str(f, name, sizeof(name));
        if (n < 0 || fread(rec, sizeof(rec), 1, f) != 1 || e->chnl_num >= 64) {
            return -1;
        }
        struct exr_chlist *c = realloc(e->chnls, sizeof(*c) * (e->chnl_num + 1));
        if (!c) {
            return -1;
        }
        e->chnls = c;
        c += e->chnl_num++;
        memset(c, 0, sizeof(*c));
        c->name = malloc((size_t)n + 1);
        if (!c->name) {
            return -1;
        }
        memcpy(c->name, name, (size_t)n + 1);
        memcpy(&c->pixel_type, rec, 4);
        c->plinear = rec[4];
        memcpy(&c->xsampling, rec + 8, 4);
        memcpy(&c->ysampling, rec + 12, 4);
    }
    fseek(f, end, SEEK_SET);
    return 0;
}

/* Header: (name, type, int32 size, value)* ended by an empty name */
static int
exr_read_header(EXR *e, FILE *f, uint64_t file_size)
{
    for (;;) {
        char name[256], type[256];
        uint32_t size;
        int n = exr_read_str(f, name, sizeof(name));
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            return 0;
        }
        if (exr_read_str(f, type, sizeof(type)) < 0 ||
            fread(&size, 4, 1, f) != 1 ||
            size > file_size - (uint64_t)ftell(f)) {
            return -1;
        }
        long next = ftell(f) + (long)size;
        VINFO(exr, "%s: %s: %u", name, type, size);
        if (!strcmp("channels", name)) {
            if (exr_read_chlist(e, f, size) < 0) {
                return -1;
            }
        } else if (!strcmp("compression", name) && size == 1) {
            e->compression = (uint32_t)fgetc(f);
        } else if (!strcmp("dataWindow", name) && size == 16) {
            FFREAD(&e->data_win, 16, 1, f);
        } else if (!strcmp("displayWindow", name) && size == 16) {
            FFREAD(&e->display_win, 16, 1, f);
        } else if (!strcmp("lineOrder", name) && size == 1) {
            e->lineorder = (uint8_t)fgetc(f);
        } else if (!strcmp("envmap", name) && size == 1) {
            e->envmap = (uint8_t)fgetc(f);
        } else if (!strcmp("pixelAspectRatio", name) && size == 4) {
            FFREAD(&e->aspect_ratio, 4, 1, f);
        } else if (!strcmp("screenWindowWidth", name) && size == 4) {
            FFREAD(&e->win_width, 4, 1, f);
        } else if (!strcmp("screenWindowCenter", name) && size == 8) {
            FFREAD(&e->win_center, 8, 1, f);
        }
        fseek(f, next, SEEK_SET);
    }
}

union fp32
{
    uint32_t u;
    float f;
};

static float 
uint16_cov_float(uint16_t value)
{
    const union fp32 magic = { (254U - 15U) << 23 };
    const union fp32 was_infnan = { (127U + 16U) << 23 };
    union fp32 out;

    out.u = (value & 0x7FFFU) << 13;   /* exponent/mantissa bits */
    out.f *= magic.f;                  /* exponent adjust */
    if (out.f >= was_infnan.f)         /* make sure Inf/NaN survive */
    {
        out.u |= 255U << 23;
    }
    out.u |= (value & 0x8000U) << 16;  /* sign bit */

    return out.f;
}

/* linear light to 8 bit sRGB; EXR is HDR, so values past 1 (and NaN, and
 * anything negative) are clipped first */
static uint8_t 
exr_to_rgb(float v)
{
    if (!(v > 0.0f)) {
        return 0;
    }
    if (v >= 1.0f) {
        return 255;
    }
    double s = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
    return (uint8_t)(s * 255.0 + 0.5);
}

static uint8_t
exr_alpha(float v)
{
    if (!(v > 0.0f)) {
        return 0;
    }
    return v >= 1.0f ? 255 : (uint8_t)(v * 255.0f + 0.5f);
}

static float
exr_sample(const uint8_t *p, uint32_t type)
{
    if (type == 1) {
        uint16_t h;
        memcpy(&h, p, 2);
        return uint16_cov_float(h);
    }
    if (type == 2) {
        float v;
        memcpy(&v, p, 4);
        return v;
    }
    uint32_t u;
    memcpy(&u, p, 4);
    return (float)u;
}

/* OpenEXR's RLE: a signed count, negative for that many literal bytes,
 * otherwise count + 1 copies of the next byte */
static int
exr_unrle(const uint8_t *in, size_t len, uint8_t *out, size_t outlen)
{
    size_t i = 0, o = 0;
    while (i < len) {
        int8_t n = (int8_t)in[i++];
        if (n < 0) {
            size_t run = (size_t)(-n);
            if (run > len - i || run > outlen - o) {
                return -1;
            }
            memcpy(out + o, in + i, run);
            i += run;
            o += run;
        } else {
            size_t run = (size_t)n + 1;
            if (i >= len || run > outlen - o) {
                return -1;
            }
            memset(out + o, in[i++], run);
            o += run;
        }
    }
    return o == outlen ? 0 : -1;
}

/* RLE and ZIP store the bytes delta coded and split in two halves (the
 * even and the odd bytes); undo both into out */
static void
exr_unpredict(uint8_t *t, size_t n, uint8_t *out)
{
    for (size_t i = 1; i < n; i++) {
        t[i] = (uint8_t)(t[i - 1] + t[i] - 128);
    }
    size_t half = (n + 1) / 2;
    for (size_t i = 0; i < n; i++) {
        out[i] = (i & 1) ? t[half + i / 2] : t[i / 2];
    }
}

static void
EXR_free(struct pic* p);

static struct pic* 
EXR_load(const char* filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    struct pic * p = pic_alloc(sizeof(EXR));
    EXR * e = p->pic;
    uint64_t *offset = NULL;
    uint8_t *packed = NULL, *tmp = NULL, *block = NULL;

    fseek(f, 0, SEEK_END);
    uint64_t file_size = (uint64_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fread(&e->h, sizeof(struct exr_header), 1, f) != 1 ||
        exr_read_header(e, f, file_size) < 0) {
        VERR(exr, "damaged header");
        goto fail;
    }
    /* single part scanline images, the colour channels by name */
    int64_t width = (int64_t)e->data_win.xMax - e->data_win.xMin + 1;
    int64_t height = (int64_t)e->data_win.yMax - e->data_win.yMin + 1;
    int lines = e->compression == 0 || e->compression == 1 || e->compression == 2 ? 1 :
                e->compression == 3 ? 16 : 0;
    if (e->h.multipart || e->h.single_tile || e->h.no_image || !lines ||
        width <= 0 || height <= 0 || width > 65536 || height > 65536 ||
        width * height > (1 << 28) || e->chnl_num == 0) {
        VERR(exr, "unsupported image: %lldx%lld, compression %u, %s",
             (long long)width, (long long)height, e->compression,
             e->h.single_tile ? "tiled" : e->h.multipart ? "multipart" : "scanline");
        goto fail;
    }
    int slot[64];                 /* byte in B,G,R,A each channel feeds */
    size_t line_bytes = 0;
    int has_colour = 0;
    for (int i = 0; i < e->chnl_num; i++) {
        struct exr_chlist *c = &e->chnls[i];
        if (!exr_type_size(c->pixel_type) || c->xsampling != 1 || c->ysampling != 1) {
            VERR(exr, "channel %s: type %u, sampling %u x %u not supported",
                 c->name, c->pixel_type, c->xsampling, c->ysampling);
            goto fail;
        }
        slot[i] = !strcmp(c->name, "B") ? 0 : !strcmp(c->name, "G") ? 1 :
                  !strcmp(c->name, "R") ? 2 : !strcmp(c->name, "A") ? 3 :
                  !strcmp(c->name, "Y") ? 4 : -1;
        has_colour |= slot[i] >= 0 && slot[i] != 3;
        line_bytes += (size_t)width * exr_type_size(c->pixel_type);
    }
    if (!has_colour) {
        VERR(exr, "no R, G, B or Y channel");
        goto fail;
    }

    p->width = (int)width;
    p->height = (int)height;
    p->depth = 32;
    p->pitch = p->width * 4;
    e->data = malloc((size_t)p->pitch * p->height);
    uint32_t nblocks = (uint32_t)((height + lines - 1) / lines);
    offset = malloc(sizeof(uint64_t) * nblocks);
    block = malloc(line_bytes * lines);
    tmp = malloc(line_bytes * lines);
    packed = malloc(line_bytes * lines + 64);
    if (!e->data || !offset || !block || !tmp || !packed ||
        fread(offset, sizeof(uint64_t), nblocks, f) != nblocks) {
        goto fail;
    }
    for (size_t i = 0; i < (size_t)p->width * p->height; i++) {
        memcpy(e->data + i * 4, "\0\0\0\xff", 4);   /* opaque black */
    }

    /* every block: int32 y, int32 packed size, the packed lines; the
     * offset table lists them in increasing y whatever lineOrder says */
    for (uint32_t b = 0; b < nblocks; b++) {
        int32_t hdr[2];
        if (offset[b] > file_size - 8) {
            goto fail;
        }
        fseek(f, (long)offset[b], SEEK_SET);
        if (fread(hdr, 4, 2, f) != 2) {
            goto fail;
        }
        int64_t y0 = (int64_t)hdr[0] - e->data_win.yMin;
        if (y0 < 0 || y0 >= height) {
            goto fail;
        }
        int nl = (int)(height - y0 < lines ? height - y0 : lines);
        size_t raw = line_bytes * (size_t)nl;
        uint32_t psize = (uint32_t)hdr[1];
        if (psize > raw + 64 || psize > file_size - (uint64_t)ftell(f) ||
            fread(packed, 1, psize, f) != psize) {
            goto fail;
        }
        if (e->compression == 0 || psize == raw) {
            /* stored: also what a compressor leaves when it would not shrink */
            if (psize != raw) {
                goto fail;
            }
            memcpy(block, packed, raw);
        } else if (e->compression == 1) {
            if (exr_unrle(packed, psize, tmp, raw) < 0) {
                goto fail;
            }
            exr_unpredict(tmp, raw, block);
        } else {
            int out = (int)raw;
            deflate_decode(packed, (int)psize, tmp, &out);
            if (out != (int)raw) {
                goto fail;
            }
            exr_unpredict(tmp, raw, block);
        }
        /* each line holds every channel's samples in turn */
        const uint8_t *src = block;
        for (int l = 0; l < nl; l++) {
            uint8_t *row = e->data + (size_t)(y0 + l) * p->pitch;
            for (int i = 0; i < e->chnl_num; i++) {
                int ts = exr_type_size(e->chnls[i].pixel_type);
                for (int64_t x = 0; x < width; x++, src += ts) {
                    float v = exr_sample(src, e->chnls[i].pixel_type);
                    uint8_t *d = row + x * 4;
                    if (slot[i] == 4) {
                        d[0] = d[1] = d[2] = exr_to_rgb(v);
                    } else if (slot[i] == 3) {
                        d[3] = exr_alpha(v);
                    } else if (slot[i] >= 0) {
                        d[slot[i]] = exr_to_rgb(v);
                    }
                }
            }
        }
    }

    fclose(f);
    free(offset);
    free(packed);
    free(tmp);
    free(block);
    p->pixels = e->data;
    p->format = CS_PIXELFORMAT_BGRA_BYTES;
    return p;

fail:
    fclose(f);
    free(offset);
    free(packed);
    free(tmp);
    free(block);
    EXR_free(p);
    return NULL;
}


static void 
EXR_free(struct pic* p)
{
    EXR * e = (EXR *)p->pic;
    for (int i = 0; i < e->chnl_num; i ++) {
        free(e->chnls[i].name);
    }
    if (e->chnls)
        free(e->chnls);
    if (e->data)
        free(e->data);
    pic_free(p);
}


static void 
EXR_info(FILE* f, struct pic* p)
{
    EXR * e = (EXR *)p->pic;
    fprintf(f, "EXR file formart:\n");
    fprintf(f, "-------------------------------------\n");
    fprintf(f, "\tversion %d, %s %s\n", e->h.version,
            e->h.single_tile ? "singlepart" : (!e->h.no_image &&
            !e->h.multipart) ? "singlepart" : "multipart", e->h.long_name?"long_name":"no_long_name");
    fprintf(f, "\tcompression %d, lineOrder %d\n", e->compression, e->lineorder);
    fprintf(f, "\tdata win: x %d - %d , y %d - %d\n", e->data_win.xMin, e->data_win.xMax,
                            e->data_win.yMin, e->data_win.yMax);
    fprintf(f, "\tdisplay win: x %d - %d , y %d - %d\n", e->display_win.xMin, e->display_win.xMax,
                            e->display_win.yMin, e->display_win.yMax);
    fprintf(f, "\taspect ratio %f\n", e->aspect_ratio);
    fprintf(f, "\twin width %f, center %f,%f\n", e->win_width, e->win_center.v[0], e->win_center.v[1]);
    for (int i = 0; i < e->chnl_num; i ++) {
        fprintf(f, "\tchannel list %s: type %d, linear %d, xsampling %d, ysampling %d\n", e->chnls[i].name,
              e->chnls[i].pixel_type, e->chnls[i].plinear, e->chnls[i].xsampling, e->chnls[i].ysampling);
    }

}


static struct file_ops exr_ops = {
    .name = "EXR",
    .probe = EXR_probe,
    .load = EXR_load,
    .free = EXR_free,
    .info = EXR_info,
};

void EXR_init(void)
{
    file_ops_register(&exr_ops);
}
