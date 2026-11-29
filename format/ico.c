#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>

#include "colorspace.h"
#include "mfile.h"
#include "utils.h"
#include "ico.h"
#include "png.h"
#include "file.h"
#include "vlog.h"

static void ICO_free(struct pic *p);

VLOG_REGISTER(ico, INFO)

static int
ICO_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    struct ico_header head;
    int len = fread(&head, sizeof(struct ico_header), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    // a tga header also starts with two zero bytes and a small type field, so
    // the entry count is what tells them apart
    if (head.rsv_zero == 0 && (head.type == 1 || head.type == 2) && head.num > 0)
        return 0;

    return -EINVAL;
}

/* entry size: 0 in the directory means 256 */
static int
ico_dim(uint8_t v)
{
    return v ? v : 256;
}

static const uint8_t png_magic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

/* A PNG compressed entry (Vista and later): hand the bytes to the PNG
 * decoder, which yields B,G,R,A */
static uint8_t *
ico_decode_png(FILE *f, uint32_t size, int *w, int *h)
{
    uint8_t *buf = malloc(size);
    if (!buf || fread(buf, 1, size, f) != size) {
        free(buf);
        return NULL;
    }
    FILE *m = fmemopen(buf, size, "rb");
    struct pic *p = m ? PNG_load_stream(m, 0) : NULL;
    uint8_t *out = NULL;
    if (p) {
        out = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch, p->format);
        *w = p->width;
        *h = p->height;
        PNG_free_pic(p);
    }
    free(buf);
    return out;
}

/* A BMP entry: a BITMAPINFOHEADER without the file header, an XOR (colour)
 * bitmap of height / 2 rows stored bottom up, then a 1 bit AND mask whose
 * set bits are transparent.  32 bit entries carry their own alpha. */
static uint8_t *
ico_decode_bmp(FILE *f, struct ico_image_data *img, uint32_t size, int *w, int *h)
{
    struct icobmp_info_header *bi = &img->bmpinfo;
    int bits = bi->bit_count;
    int width = bi->width, height = bi->height / 2;

    if (bi->size < 40 || bi->size > size || width <= 0 || height <= 0 ||
        width > 1024 || height > 1024 || bi->compression != 0 ||
        (bits != 1 && bits != 4 && bits != 8 && bits != 24 && bits != 32)) {
        VERR(ico, "unsupported entry %dx%d, %d bits, compression %u", width,
             height, bits, bi->compression);
        return NULL;
    }
    fseek(f, (long)bi->size - (long)sizeof(*bi), SEEK_CUR);
    uint32_t ncolors = 0;
    if (bits <= 8) {
        ncolors = bi->colors_used ? bi->colors_used : 1u << bits;
        if (ncolors > 256) {
            return NULL;
        }
        img->color = calloc(ncolors, sizeof(struct icobmp_color_entry));
        if (!img->color ||
            fread(img->color, sizeof(struct icobmp_color_entry), ncolors, f) != ncolors) {
            return NULL;
        }
    }
    size_t stride = (((size_t)width * bits + 31) / 32) * 4;
    size_t mask_stride = (((size_t)width + 31) / 32) * 4;
    uint8_t *row = malloc(stride > mask_stride ? stride : mask_stride);
    uint8_t *out = calloc((size_t)width * height, 4);
    if (!row || !out) {
        free(row);
        free(out);
        return NULL;
    }
    int any_alpha = 0;
    for (int y = height - 1; y >= 0; y--) {
        if (fread(row, stride, 1, f) != 1) {
            break;
        }
        uint8_t *d = out + (size_t)y * width * 4;
        for (int x = 0; x < width; x++, d += 4) {
            if (bits <= 8) {
                size_t bit = (size_t)x * bits;
                unsigned i = (row[bit >> 3] >> (8 - bits - (bit & 7))) & ((1u << bits) - 1);
                const struct icobmp_color_entry *c = i < ncolors ? &img->color[i] : NULL;
                d[0] = c ? c->blue : 0;
                d[1] = c ? c->green : 0;
                d[2] = c ? c->red : 0;
                d[3] = 0xFF;
            } else {
                const uint8_t *s = row + (size_t)x * (bits / 8);
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                d[3] = bits == 32 ? s[3] : 0xFF;
                any_alpha |= bits == 32 && s[3];
            }
        }
    }
    /* the AND mask decides transparency unless 32 bit pixels brought their
     * own alpha (some writers leave that channel zero, then the mask rules) */
    int use_mask = bits != 32 || !any_alpha;
    for (int y = height - 1; y >= 0 && use_mask; y--) {
        if (fread(row, mask_stride, 1, f) != 1) {
            break;
        }
        uint8_t *d = out + (size_t)y * width * 4;
        for (int x = 0; x < width; x++) {
            d[x * 4 + 3] = (row[x >> 3] >> (7 - (x & 7))) & 1 ? 0 : 0xFF;
        }
    }
    free(row);
    *w = width;
    *h = height;
    return out;
}

static struct pic* 
ICO_load(const char *filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    struct pic *p = pic_alloc(sizeof(ICO));
    ICO *c = p->pic;
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fread(&c->head, sizeof(struct ico_header), 1, f) != 1 || c->head.num == 0) {
        fclose(f);
        ICO_free(p);
        return NULL;
    }
    // ICO_free walks these, so the entries a bail out skipped must be null
    c->dir = calloc(c->head.num, sizeof(struct ico_directory));
    c->images = calloc(c->head.num, sizeof(struct ico_image_data));
    if (!c->dir || !c->images ||
        fread(c->dir, sizeof(struct ico_directory), c->head.num, f) != c->head.num) {
        fclose(f);
        ICO_free(p);
        return NULL;
    }

    /* read every entry's header for the info dump; decode only the largest
     * picture, preferring the deeper one at equal size */
    int select = -1;
    long best = -1;
    for (int i = 0; i < c->head.num; i++) {
        struct ico_directory *d = &c->dir[i];
        if (d->offset >= (uint64_t)file_size || d->size > (uint64_t)file_size - d->offset) {
            continue;
        }
        uint8_t magic[8] = {0};
        fseek(f, d->offset, SEEK_SET);
        if (fread(magic, 1, 8, f) != 8) {
            continue;
        }
        c->images[i].is_png = !memcmp(magic, png_magic, 8);
        if (!c->images[i].is_png) {
            fseek(f, d->offset, SEEK_SET);
            if (fread(&c->images[i].bmpinfo, sizeof(struct icobmp_info_header), 1, f) != 1) {
                continue;
            }
        }
        long score = (long)ico_dim(d->width) * ico_dim(d->height) * 64 +
                     (d->depth <= 64 ? d->depth : 0);
        if (score > best) {
            best = score;
            select = i;
        }
    }
    if (select >= 0) {
        struct ico_directory *d = &c->dir[select];
        struct ico_image_data *img = &c->images[select];
        int w = 0, h = 0;
        fseek(f, d->offset, SEEK_SET);
        if (img->is_png) {
            img->data = ico_decode_png(f, d->size, &w, &h);
        } else {
            fseek(f, sizeof(struct icobmp_info_header), SEEK_CUR);
            img->data = ico_decode_bmp(f, img, d->size, &w, &h);
        }
        if (img->data) {
            VINFO(ico, "%d images, decoded the %dth, %dx%d", c->head.num,
                  select + 1, w, h);
            p->width = w;
            p->height = h;
            p->depth = 32;
            p->pitch = w * 4;
            p->pixels = img->data;
            p->format = CS_PIXELFORMAT_BGRA_BYTES;
        }
    }
    fclose(f);
    if (!p->pixels) {
        ICO_free(p);
        return NULL;
    }
    return p;
}

static void 
ICO_free(struct pic *p)
{
    ICO *c = (ICO *)p->pic;
    for (int i = 0; c->images && i < c->head.num; i ++) {
        free(c->images[i].color);
        free(c->images[i].data);
    }
    if (c->images)
        free(c->images);
    if (c->dir)
        free(c->dir);
    pic_free(p);
}

static void 
ICO_info(FILE *f, struct pic* p)
{
    ICO *c = (ICO *)p->pic;
    fprintf(f, "%s file format\n", c->head.type == 1 ? "ICO" : "CUR");
    fprintf(f, "\timage nums: %d\n", c->head.num);
    for (int i = 0; i < c->head.num; i ++) {
        fprintf(f, "\t%dth image:\n", i + 1);
        fprintf(f, "\twidth %d, height %d\n", c->dir[i].width, c->dir[i].height);
        fprintf(f, "\tdir color_num %d, planes %d\n", c->dir[i].color_num, c->dir[i].planes);
        fprintf(f, "\tdir depth %d, size %d, offset %d\n", c->dir[i].depth, c->dir[i].size, c->dir[i].offset);
        if (c->images[i].is_png) {
            fprintf(f, "\tPNG compressed\n-------------------------\n");
            continue;
        }
        fprintf(f, "\tbmp depth %d, compression %d\n", c->images[i].bmpinfo.bit_count,
                                            c->images[i].bmpinfo.compression);
        fprintf(f, "\tbmp width %d, height %d, color_used %d\n", c->images[i].bmpinfo.width,
                                            c->images[i].bmpinfo.height, c->images[i].bmpinfo.colors_used);
        fprintf(f, "-------------------------\n");
    }
}

/* Write a one-entry icon whose image is a PNG stream (Vista and later),
 * which keeps full 8 bit alpha.  The directory holds sizes as one byte
 * each, 0 meaning 256, so larger pictures are refused. */
static void
ICO_encode(struct pic *p, const char *fname)
{
    if (p->width <= 0 || p->height <= 0 || p->width > 256 || p->height > 256) {
        VERR(ico, "%dx%d: icons are at most 256x256", p->width, p->height);
        return;
    }
    FILE *f = fopen(fname, "wb");
    if (!f) {
        VERR(ico, "cannot write %s", fname);
        return;
    }
    struct ico_header head = {0, 1, 1};
    struct ico_directory dir;
    memset(&dir, 0, sizeof(dir));
    dir.width = (uint8_t)(p->width & 0xFF);       /* 256 is stored as 0 */
    dir.height = (uint8_t)(p->height & 0xFF);
    dir.planes = 1;
    dir.depth = 32;
    dir.offset = sizeof(head) + sizeof(dir);
    int ok = fwrite(&head, sizeof(head), 1, f) == 1 &&
             fwrite(&dir, sizeof(dir), 1, f) == 1 &&
             PNG_encode_stream(p, f) == 0;
    long end = ok ? ftell(f) : -1;
    if (end > (long)dir.offset) {
        /* the PNG's length is known only now */
        dir.size = (uint32_t)(end - (long)dir.offset);
        ok = fseek(f, sizeof(head), SEEK_SET) == 0 &&
             fwrite(&dir, sizeof(dir), 1, f) == 1;
    } else {
        ok = 0;
    }
    if (!file_encode_finish(f, fname, ok)) {
        VERR(ico, "cannot encode %s", fname);
    }
}

static struct file_ops ico_ops = {
    .name = "ICO",
    .probe = ICO_probe,
    .load = ICO_load,
    .free = ICO_free,
    .info = ICO_info,
    .encode = ICO_encode,
};

void 
ICO_init(void)
{
    file_ops_register(&ico_ops);
}
