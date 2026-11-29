#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "file.h"
#include "mfile.h"
#include "tga.h"
#include "colorspace.h"
#include "utils.h"
#include "vlog.h"

VLOG_REGISTER(tga, DEBUG)

static int 
TGA_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    // size_t extra_size = 0;
    struct tga_footer tailer;
    fseek(f, -sizeof(struct tga_footer), SEEK_END);
    // size_t filesize = ftell(f) + sizeof(struct tga_footer);
    size_t len = fread(&tailer, sizeof(struct tga_footer), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    if(tailer.end == '.' && tailer.zero == 0 &&
        !memcmp(tailer.signature, "TRUEVISION-XFILE", 16)) {
        return 0;
    }

    //no optional footer, read header 
    struct tga_header header;
    fseek(f, 0, SEEK_SET);
    len = fread(&header, sizeof(struct tga_header), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    // extra_size += header.ident_size;
    // if (header.color_map_type == 1) {
    //     extra_size += header.color_map_length * (header.color_map_entry_size >> 3);
    // }
    //judge by section size
    if (header.bits_depth>>3 > 0 && header.bits_depth%8 == 0) 
        return 0;
   
    return -EINVAL;
}

static void 
read_color_map(TGA *t, FILE *f)
{
    /* The file holds color_map_length entries for the indices starting at
     * color_map_first_index.  Pixels are 8 bit indices, so keep a 256
     * entry table (unlisted indices stay black) and turn 15/16, 24 and 32
     * bit entries, stored B,G,R(,A) or as 5:5:5, into the same 3 bytes in
     * file order: blue, green, red. */
    int esize = (t->head.color_map_entry_size + 7) / 8;
    t->cmap = calloc(256, sizeof(struct tga_color));
    if (!t->cmap || esize < 2 || esize > 4) {
        return;
    }
    for (int i = 0; i < t->head.color_map_length; i++) {
        uint8_t e[4];
        if (fread(e, (size_t)esize, 1, f) != 1) {
            return;
        }
        int idx = t->head.color_map_first_index + i;
        if (idx > 255) {
            continue;
        }
        struct tga_color *c = &t->cmap[idx];
        if (esize == 2) {
            unsigned v = (unsigned)(e[0] | e[1] << 8);
            c->r = (uint8_t)((v & 0x1F) * 255 / 31);           /* blue */
            c->g = (uint8_t)(((v >> 5) & 0x1F) * 255 / 31);
            c->b = (uint8_t)(((v >> 10) & 0x1F) * 255 / 31);   /* red */
        } else {
            c->r = e[0];
            c->g = e[1];
            c->b = e[2];
        }
    }
}

static void 
read_uncompress_data(TGA *t, FILE *f)
{
    int pitch = (((((t->head.width + 3) >> 2) << 2) * 32 + 32 - 1) >> 5) << 2;
    if (t->head.image_type == IMAGE_UNCONPRESS_RGB) {
        for (int i = t->head.height-1; i >= 0; i --) {
            if (t->head.bits_depth >16) { //24, 32
                for (int j = 0; j < t->head.width; j ++) {
                    FFREAD_IGNORE(t->data + pitch * i + j * 4, t->head.bits_depth>>3, 1, f);
                }
            } else if (t->head.bits_depth == 16) {
                //take it as RGB555
                for (int j = 0; j < t->head.width; j ++) {
                    uint16_t svalue;
                    FFREAD_IGNORE(&svalue, 2, 1, f);
                    /* the pixels are XRGB8888, so the blue bits come first */
                    t->data[pitch * i + j * 4] = (uint8_t)((svalue & 0x1F) * 255 / 31);
                    t->data[pitch * i + j * 4 + 1] = (uint8_t)(((svalue >> 5) & 0x1F) * 255 / 31);
                    t->data[pitch * i + j * 4 + 2] = (uint8_t)(((svalue >> 10) & 0x1F) * 255 / 31);
                }
            }
        }
    } else if (t->head.image_type == IMAGE_UNCOMPRESS_INDEXED) {
        for (int i = t->head.height-1; i >= 0; i --) {
            for (int j = 0; j < t->head.width; j ++) {
                int k = fgetc(f);
                if (k == EOF || !t->cmap) {
                    return;
                }
                t->data[pitch * i + j * 4] = t->cmap[k].r;
                t->data[pitch * i + j * 4 + 1] = t->cmap[k].g;
                t->data[pitch * i + j * 4 + 2] = t->cmap[k].b;
            }
        }
    }
}

static void 
read_compress_data(TGA *t, FILE *f)
{
    uint32_t vl;
    int rl = 0;
    int raw = 0;
    int pitch = (((((t->head.width + 3) >> 2) << 2) * 32 + 32 - 1) >> 5) << 2;
    if (t->head.image_type == IMAGE_RLE_RGB) {
        for (int i = t->head.height - 1; i >= 0; i --) {
            for (int j = 0; j < t->head.width; j ++) {
                if (t->head.bits_depth > 16) {
                    if (rl == 0 && raw == 0) {
                        vl = fgetc(f);
                        if (vl & 0x80) { //RLE
                            rl = (vl & 0x7F) + 1;
                            FFREAD_IGNORE(&vl, (t->head.bits_depth>>3), 1, f);
                        } else { //RAW
                            raw = (vl + 1);
                        }
                    }
                    if (rl == 0 && raw != 0) {
                        FFREAD_IGNORE(t->data +pitch * i + j * 4, (t->head.bits_depth>>3), 1, f);
                        raw --;
                    } else if (rl != 0 && raw == 0) {
                        *(uint32_t *)(t->data + pitch * i + j * 4) = vl;
                        rl --;
                    }
                
                }
            }
        }
    }
}

static struct pic* 
TGA_load(const char *filename, int skip_flag UNUSED)
{
    FILE *f = mfile_open(filename);
    if (f == NULL) {
        return NULL;
    }
    struct pic *p = pic_alloc(sizeof(TGA));
    TGA *t = p->pic;
    FFREAD_IGNORE(&t->head, sizeof(struct tga_header), 1, f);
    /* the readers move bits_depth / 8 bytes into a 4 byte pixel, so only
     * the depths TGA defines are safe; an empty image has nothing to read */
    if (t->head.width == 0 || t->head.height == 0 ||
        (t->head.bits_depth != 8 && t->head.bits_depth != 15 &&
         t->head.bits_depth != 16 && t->head.bits_depth != 24 &&
         t->head.bits_depth != 32)) {
        fclose(f);
        pic_free(p);
        return NULL;
    }
    p->depth = 32;
    /* rows are padded to a multiple of 4 pixels; that is pitch only, the
     * picture is as wide as the header says */
    p->width = t->head.width;
    p->height = t->head.height;
    p->pitch = ((((t->head.width + 3) >> 2) << 2) * p->depth + 31) >> 5 << 2;
    p->left = t->head.xstart;
    p->top = t->head.ystart;
    // the readers below fill only the 3 color bytes of each pixel
    t->data = calloc(1, (size_t)p->height * p->pitch);
    if (!t->data) {
        fclose(f);
        pic_free(p);
        return NULL;
    }
    if (t->head.color_map_type) {
        read_color_map(t, f);
    }
    switch (t->head.image_type) {
        case IMAGE_UNCONPRESS_RGB:
        case IMAGE_UNCOMPRESS_INDEXED:
        case IMAGE_UNCONPRESS_GREY:
            read_uncompress_data(t, f);
            break;
        case IMAGE_RLE_RGB:
            read_compress_data(t, f);
            break;
        default:
            break;
    }
    fclose(f);
    p->pixels = t->data;
    p->format = CS_PIXELFORMAT_RGB888;
    return p;
}

static void 
TGA_free(struct pic *p)
{
    TGA *t = (TGA *)p->pic;
    if(t->cmap)
        free(t->cmap);
    if(t->data)
        free(t->data);
    pic_free(p);
}

static void 
TGA_info(FILE *f, struct pic* p)
{
    TGA *t = (TGA *)p->pic;
    fprintf(f, "TGA file formart:\n");
    fprintf(f, "-------------------------\n");
    fprintf(f, "\twidth %d: height %d\n", t->head.width, t->head.height);
    fprintf(f, "\tdepth %d format %d\n", t->head.bits_depth, t->head.image_type);
    if (t->head.color_map_type) {
        fprintf(f, "\tcolormap size %d, entry bits %d\n", t->head.color_map_length, t->head.color_map_entry_size);
        fprintf(f, "\tcolormap first index at %u\n", t->head.color_map_first_index);
    }
}

/* RLE one row of n pixels of bpp bytes into out, packets never crossing
 * the row as TGA 2.0 asks.  A run of two or more equal pixels becomes a
 * repeat packet, anything else a raw packet; both hold at most 128 pixels.
 * Returns the bytes written; out needs n * bpp + (n + 127) / 128. */
static size_t
tga_rle_row(const uint8_t *row, int n, int bpp, uint8_t *out)
{
    size_t o = 0;
    int x = 0;
    while (x < n) {
        int run = 1;
        while (x + run < n && run < 128 &&
               !memcmp(row + (size_t)(x + run) * bpp, row + (size_t)x * bpp,
                       (size_t)bpp)) {
            run++;
        }
        if (run >= 2) {
            out[o++] = (uint8_t)(0x80 | (run - 1));
            memcpy(out + o, row + (size_t)x * bpp, (size_t)bpp);
            o += (size_t)bpp;
            x += run;
            continue;
        }
        /* raw: up to the next pair of equal pixels */
        int len = 1;
        while (x + len < n && len < 128 &&
               !(x + len + 1 < n &&
                 !memcmp(row + (size_t)(x + len) * bpp,
                         row + (size_t)(x + len + 1) * bpp, (size_t)bpp))) {
            len++;
        }
        out[o++] = (uint8_t)(len - 1);
        memcpy(out + o, row + (size_t)x * bpp, (size_t)len * bpp);
        o += (size_t)len * bpp;
        x += len;
    }
    return o;
}

/* Write a true-colour TGA, rows bottom up as the decoder above expects.
 * Opaque pictures are stored as 24 bit B,G,R; any translucent pixel
 * switches to 32 bit B,G,R,A with 8 alpha bits.  The pixels are RLE
 * compressed (type 10) when that comes out smaller, uncompressed (type 2)
 * otherwise.  The TGA 2.0 footer is appended so the file probes as TGA
 * unambiguously. */
static void
TGA_encode(struct pic *p, const char *fname)
{
    if (p->width <= 0 || p->height <= 0 ||
        p->width > 0xFFFF || p->height > 0xFFFF) {
        VERR(tga, "%dx%d does not fit a TGA header", p->width, p->height);
        return;
    }
    uint8_t *bgra = cs_to_bgra32(p->pixels, p->width, p->height, p->pitch,
                                 p->format);
    if (!bgra) {
        VERR(tga, "cannot encode pixel format 0x%x", (unsigned)p->format);
        return;
    }
    size_t npix = (size_t)p->width * p->height;
    int bpp = 3;
    for (size_t i = 0; i < npix; i++) {
        if (bgra[4 * i + 3] != 0xFF) {
            bpp = 4;
            break;
        }
    }
    size_t row_len = (size_t)p->width * bpp;
    size_t raw_len = row_len * p->height;
    size_t rle_cap = raw_len + (size_t)p->height * ((p->width + 127) / 128);
    uint8_t *raw = malloc(raw_len);
    uint8_t *rle = malloc(rle_cap);
    if (!raw || !rle) {
        VERR(tga, "out of memory for %dx%d", p->width, p->height);
        free(raw);
        free(rle);
        free(bgra);
        return;
    }
    for (int y = 0; y < p->height; y++) {
        const uint8_t *s = bgra + (size_t)(p->height - 1 - y) * p->width * 4;
        uint8_t *d = raw + (size_t)y * row_len;
        for (int x = 0; x < p->width; x++, s += 4, d += bpp) {
            memcpy(d, s, (size_t)bpp);
        }
    }
    size_t rle_len = 0;
    for (int y = 0; y < p->height; y++) {
        rle_len += tga_rle_row(raw + (size_t)y * row_len, p->width, bpp,
                               rle + rle_len);
    }
    int use_rle = rle_len < raw_len;

    struct tga_header h;
    memset(&h, 0, sizeof(h));
    h.image_type = use_rle ? IMAGE_RLE_RGB : IMAGE_UNCONPRESS_RGB;
    h.width = (uint16_t)p->width;
    h.height = (uint16_t)p->height;
    h.bits_depth = (uint8_t)(bpp * 8);
    h.descriptor = bpp == 4 ? 8 : 0;    /* alpha bits; origin bottom left */
    struct tga_footer foot;
    memset(&foot, 0, sizeof(foot));
    memcpy(foot.signature, "TRUEVISION-XFILE", 16);
    foot.end = '.';

    FILE *f = fopen(fname, "wb");
    int ok = f && fwrite(&h, sizeof(h), 1, f) == 1 &&
             fwrite(use_rle ? rle : raw, use_rle ? rle_len : raw_len, 1, f) == 1 &&
             fwrite(&foot, sizeof(foot), 1, f) == 1;
    if (!file_encode_finish(f, fname, ok)) {
        VERR(tga, "cannot write %s", fname);
    }
    free(raw);
    free(rle);
    free(bgra);
}

static struct file_ops tga_ops = {
    .name = "TGA",
    .probe = TGA_probe,
    .load = TGA_load,
    .free = TGA_free,
    .info = TGA_info,
    .encode = TGA_encode,
};

void TGA_init(void)
{
    file_ops_register(&tga_ops);
}
