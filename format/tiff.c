
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "byteorder.h"
#include "file.h"
#include "mfile.h"
#include "tiff.h"
#include "lzw.h"
#include "vlog.h"
#include "utils.h"
#include "colorspace.h"

VLOG_REGISTER(tiff, INFO)

static int
TIFF_probe(FILE *f)
{
    if (f == NULL) {
        return -ENOENT;
    }
    struct tiff_file_header h;
    int len = fread(&h, sizeof(h), 1, f);
    if (len < 1) {
        return -EBADF;
    }
    if (h.byteorder == 0x4D4D) {
        h.version = SWAP(h.version);
    }
    if (h.version == 42) {
        if (h.byteorder == 0x4D4D || h.byteorder == 0x4949)
            return 0;
    } 

    return -EINVAL;
}

static int 
get_tag_type_size(uint16_t type)
{
    static int types[] = {
        [TAG_BYTE] = 1,
        [TAG_ASCII] = 1,
        [TAG_SBYTE] = 1,
        [TAG_UNDEFINE] = 1,
        [TAG_SHORT] = 2,
        [TAG_SSHORT] = 2,
        [TAG_LONG] = 4,
        [TAG_SLONG] = 4,
        [TAG_FLOAT] = 4,
        [TAG_RATIONAL] = 8,
        [TAG_SRATIONAL] = 8,
        [TAG_DOUBLE] = 8,
    };
    if (type > 12) {
        return 0;
    }
    return types[type];
}

static void
read_de(TIFF *t, struct tiff_directory_entry *de, FILE *f)
{
    FFREAD_IGNORE(de, 12, 1, f);
    BYTEORDER(de->tag);
    BYTEORDER(de->type);
    BYTEORDER(de->num);
    BYTEORDER(de->offset);
    uint64_t tlen = (uint64_t)get_tag_type_size(de->type) * de->num;
    VDBG(tiff, "TAG %d TYPE %d, NUM %d, offset %x", de->tag, de->type, de->num, de->offset);

    long here = ftell(f);
    fseek(f, 0, SEEK_END);
    uint64_t file_size = (uint64_t)ftell(f);
    fseek(f, here, SEEK_SET);
    if (tlen <= 4 ) {
        de->value = NULL;
    } else if (de->offset > file_size || tlen > file_size - de->offset) {
        /* the values would lie past the end of the file: drop the entry */
        VERR(tiff, "tag %d: %u values at 0x%x run past the file", de->tag,
             de->num, de->offset);
        de->value = NULL;
        de->num = 0;
    } else {
        de->value = malloc(tlen);
        long pos = ftell(f);
        fseek(f, de->offset, SEEK_SET);
        FFREAD_IGNORE(de->value, tlen, 1, f);
        fseek(f, pos, SEEK_SET);
    }
}

/* a damaged file can chain its IFDs into a loop; real files have a handful */
#define TIFF_MAX_IFDS 64

static int 
read_ifd(TIFF *t, FILE *f)
{
    if (t->ifd_num >= TIFF_MAX_IFDS) {
        VERR(tiff, "more than %d IFDs, stopping", TIFF_MAX_IFDS);
        return -1;
    }
    struct tiff_file_directory *ifd = realloc(t->ifd,
        (t->ifd_num + 1) * sizeof(struct tiff_file_directory));
    if (!ifd) {
        return -1;
    }
    t->ifd = ifd;
    /* every field of the new directory is freed or read later */
    memset(&t->ifd[t->ifd_num], 0, sizeof(struct tiff_file_directory));
    t->ifd_num ++;
    FFREAD_IGNORE(&t->ifd[t->ifd_num-1].num, 2, 1, f);
    BYTEORDER(t->ifd[t->ifd_num-1].num);
    t->ifd[t->ifd_num-1].de = malloc(sizeof(struct tiff_directory_entry) * t->ifd[t->ifd_num-1].num);
    for (int i = 0; i < t->ifd[t->ifd_num-1].num; i++) {
        read_de(t, t->ifd[t->ifd_num-1].de + i, f);
    }
    FFREAD_IGNORE(&t->ifd[t->ifd_num-1].next_offset, 4, 1, f);
    BYTEORDER(t->ifd[t->ifd_num-1].next_offset);
    if(t->ifd[t->ifd_num-1].next_offset) {
        fseek(f, t->ifd[t->ifd_num-1].next_offset, SEEK_SET);
        read_ifd(t, f);
    }

    return 0;
}

static void
read_string_from_de(uint16_t byteorder, struct tiff_directory_entry *de,
                    char *str)
{
    uint64_t l = (uint64_t)get_tag_type_size(de->type) * de->num;
    uint8_t inl[4];
    const uint8_t *src = de->value;
    if (l <= 4) {
        /* values that fit are kept in the offset field itself; BYTEORDER
         * turned it into a number, put the bytes back in file order */
        for (int i = 0; i < 4; i++) {
            int sh = byteorder == 0x4D4D ? 24 - 8 * i : 8 * i;
            inl[i] = (uint8_t)(de->offset >> sh);
        }
        src = inl;
    } else if (!src) {
        l = 0;                          /* read_de dropped the values */
    }
    if (l > MAX_DESC_LEN - 1) {
        l = MAX_DESC_LEN - 1;
    }
    if (l) {
        memcpy(str, src, l);
    }
    str[l] = '\0';
}

/* store at most max values: a scalar field takes one, whatever count the
 * file declares for the tag */
static void 
read_int_from_de(uint16_t byteorder, struct tiff_directory_entry *de, uint32_t* val,
                 uint32_t max)
{
    if (!de->value && (uint64_t)get_tag_type_size(de->type) * de->num > 4) {
        return;   /* read_de dropped the values */
    }
    if ((uint64_t)get_tag_type_size(de->type) * de->num > 4) {
        for (uint32_t i = 0; i < de->num && i < max; i ++) {
            switch (de->type) {
                case TAG_BYTE:
                case TAG_SBYTE:
                    *(val +i) = de->value[i];
                    break;
                case TAG_SHORT:
                case TAG_SSHORT:
                    if (byteorder == 0x4D4D) {
                        *(val + i) = ((uint16_t)(de->value[i*2] << 8) | de->value[i*2 + 1]);
                    } else {
                        *(val + i) = ((uint16_t)(de->value[i*2 + 1] << 8) | de->value[i*2]);
                    }
                    break;
                case TAG_LONG:
                case TAG_SLONG:
                    /* widen before shifting: a byte >= 0x80 shifted by 24
                     * as an int overflows */
                    if (byteorder == 0x4D4D) {
                        *(val +i) = ((uint32_t)de->value[i*4] << 24 | (uint32_t)de->value[i*4 + 1] << 16
                            | (uint32_t)de->value[i*4 + 2] << 8 | de->value[i*4 + 3]);
                    } else {
                        *(val +i) = ((uint32_t)de->value[i*4 + 3] << 24 | (uint32_t)de->value[i*4 + 2] << 16
                            | (uint32_t)de->value[i*4 + 1] << 8 | de->value[i*4]);
                    }
                    break;
                default:
                    break;
            }
        }
    } else if (de->num == 1) {
        switch (de->type) {
            case TAG_BYTE:
            case TAG_SBYTE:
                if (byteorder == 0x4D4D) {
                    *val = de->offset >> 24;
                } else {
                    *val = (de->offset);
                }
                break;
            case TAG_SHORT:
            case TAG_SSHORT:
            if (byteorder == 0x4D4D) {
                    *val = de->offset >> 16;
                } else {
                    *val = (de->offset);
                }
                break;
            case TAG_LONG:
            case TAG_SLONG:
                *val = (de->offset);
                VDBG(tiff, "TAG %d TYPE %d NUM %d OFFSET %d", de->tag, de->type, de->num, de->offset);
                break;
            default:
                break;
        }
    }
}

static void
read_strip(struct tiff_file_directory *ifd, int id, FILE *f)
{
    /* the pixel buffer rows are padded to a multiple of 4 pixels, but a
     * strip stores its rows tight: ifd->width samples of ifd->depth bytes */
    int width = ((ifd->width + 3) >> 2) << 2;
    size_t pitch = (size_t)width * 4;
    /* SamplesPerPixel defaults to 1 when the tag is absent */
    uint32_t spp = ifd->depth ? ifd->depth : 1;
    if (spp > 4) {
        VERR(tiff, "%u samples per pixel not supported", spp);
        return;
    }
    size_t src_pitch = (size_t)ifd->width * spp;
    uint64_t row0 = (uint64_t)id * ifd->rows_per_strip;
    if (src_pitch == 0 || row0 >= ifd->height) {
        return;
    }
    /* the last strip holds whatever rows are left */
    uint32_t rows = ifd->rows_per_strip;
    if (row0 + rows > ifd->height) {
        rows = ifd->height - (uint32_t)row0;
    }
    size_t need = src_pitch * rows;

    long here = ftell(f);
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    fseek(f, here, SEEK_SET);
    uint32_t count = ifd->strip_byte_counts[id];
    if (ifd->strip_offsets[id] > (uint64_t)file_size ||
        count > (uint64_t)file_size - ifd->strip_offsets[id]) {
        VERR(tiff, "strip %d runs past the end of the file", id);
        return;
    }
    fseek(f, ifd->strip_offsets[id], SEEK_SET);
    uint8_t *raw = malloc(count ? count : 1);
    if (!raw) {
        return;
    }
    FFREAD_IGNORE(raw, count, 1, f);

    uint8_t *decode = NULL;
    size_t dec_len = 0;
    if (ifd->compression == COMPRESSION_NONE) {
        decode = raw;
        dec_len = count;
        raw = NULL;
    } else if (ifd->compression == COMPRESSION_LZW) {
        decode = malloc(need);
        if (decode) {
            int declen = lzw_decode_tiff(0, 8, raw, (int)count, decode,
                                         (int)need);
            dec_len = declen > 0 ? (size_t)declen : 0;
        }
        free(raw);
        raw = NULL;
    } else if (ifd->compression == COMPRESSION_PACKBITS) {
        decode = malloc(need);
        size_t i = 0, j = 0;
        while (decode && i < count && j < need) {
            if (raw[i] < 128) {
                /* literal run of raw[i] + 1 bytes */
                size_t rep = raw[i] + 1u;
                i ++;
                if (rep > count - i) rep = count - i;
                if (rep > need - j) rep = need - j;
                memcpy(decode + j, raw + i, rep);
                j += rep;
                i += rep;
            } else if (raw[i] > 128) {
                /* the next byte repeated 257 - raw[i] times */
                size_t rep = 257u - raw[i];
                i ++;
                if (i >= count) break;
                if (rep > need - j) rep = need - j;
                memset(decode + j, raw[i], rep);
                j += rep;
                i ++;
            } else {
                i ++;   /* 128 is a no-op */
            }
        }
        dec_len = j;
        free(raw);
    } else {
        VERR(tiff, "unsupported compression %d", ifd->compression);
        free(raw);
        return;
    }
    if (!decode) {
        return;
    }
    /* a short strip only fills the rows it has data for */
    if (dec_len < need) {
        VERR(tiff, "strip %d decodes to %zu of %zu bytes", id, dec_len, need);
        rows = (uint32_t)(dec_len / src_pitch);
    }

    for (uint32_t i = 0; i < rows; i ++) {
        uint8_t *src = decode + i * src_pitch;
        uint8_t *dst = ifd->data + (row0 + i) * pitch;
        /* predictor 2 (horizontal differencing) works on the stored samples,
         * so undo it on the row before the photometric mapping */
        if (ifd->predictor == 2) {
            for (size_t x = spp; x < src_pitch; x ++) {
                src[x] += src[x - spp];
            }
        }
        for (uint32_t j = 0; j < ifd->width; j ++) {
            const uint8_t *s = src + (size_t)j * spp;
            uint8_t *d = dst + (size_t)j * 4;
            if (ifd->metric == METRIC_RGB && spp >= 3) {
                /* stored R,G,B(,A); the buffer is B,G,R,X */
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                if (spp == 4) {
                    d[3] = s[3];
                }
            } else if (ifd->metric == METRIC_BlackIsZero && spp == 1) {
                d[0] = d[1] = d[2] = s[0];
            } else if (ifd->metric == METRIC_WhiteIsZero && spp == 1) {
                //0 as white
                d[0] = d[1] = d[2] = 0xFF - s[0];
            }
        }
    }
    free(decode);
}


static void
read_image_data(TIFF *t, FILE *f)
{
    for (int n = 0; n < t->ifd_num; n ++) {
        /* the buffer is indexed with int pitches; refuse what cannot be */
        if (t->ifd[n].width == 0 || t->ifd[n].height == 0 ||
            t->ifd[n].width > 65536 || t->ifd[n].height > 65536 ||
            (uint64_t)t->ifd[n].width * t->ifd[n].height > (1u << 28)) {
            VERR(tiff, "IFD %d: image size %ux%u not supported", n,
                 t->ifd[n].width, t->ifd[n].height);
            continue;
        }
        int height = t->ifd[n].height;
        int pitch = pic_pitch(t->ifd[n].width, 32, 4);
        if(t->ifd[n].data == NULL) {
            // strips may leave gaps in the pixel buffer
            t->ifd[n].data = calloc(1, (size_t)pitch * height);
            if (!t->ifd[n].data) {
                continue;
            }
        }
        if (t->ifd[n].strips_num == 1 && t->ifd[n].rows_per_strip == 0) {
            t->ifd[n].rows_per_strip = t->ifd[n].height;
        }
        /* every strip needs both an offset and a byte count */
        if (!t->ifd[n].strip_offsets || !t->ifd[n].strip_byte_counts) {
            continue;
        }
        if (t->ifd[n].strips_num > t->ifd[n].byte_counts_num) {
            t->ifd[n].strips_num = t->ifd[n].byte_counts_num;
        }
        for (uint32_t i = 0; i < t->ifd[n].strips_num; i ++) {
            read_strip(&t->ifd[n], i, f);
        }
    }
}

static void 
tiff_compose_image_from_de(TIFF *t)
{
    for (int i = 0; i < t->ifd_num; i ++) {
        for(int j = 0; j < t->ifd[i].num; j ++) {
            switch (t->ifd[i].de[j].tag) {
                case TID_IMAGEWIDTH:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &(t->ifd[i].width), 1);
                    VDBG(tiff, "width %d\n", t->ifd[i].width);
                    break;
                case TID_IMAGEHEIGHT:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].height, 1);
                    break;
                case TID_BITSPERSAMPLE:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], t->ifd[i].bitpersample,
                                     sizeof(t->ifd[i].bitpersample) / sizeof(uint32_t));
                    break;
                case TID_SAMPLESPERPIXEL:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].depth, 1);
                    break;
                case TID_COMPRESSION:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].compression, 1);
                    break;
                case TID_FILLORDER:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].bit_order, 1);
                    break;
                case TID_ORIENTATION:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].orientation, 1);
                    break;
                case TID_ROWSPERSTRIP:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].rows_per_strip, 1);
                    break;
                case TID_STRIPOFFSETS:
                    free(t->ifd[i].strip_offsets);
                    t->ifd[i].strips_num = t->ifd[i].de[j].num;
                    t->ifd[i].strip_offsets = calloc(t->ifd[i].de[j].num + 1, sizeof(uint32_t));
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], t->ifd[i].strip_offsets,
                                     t->ifd[i].de[j].num);
                    break;
                case TID_STRIPBYTECOUNTS:
                    /* one count per strip: size it by this tag's value
                     * count, not by the number of entries in the IFD */
                    free(t->ifd[i].strip_byte_counts);
                    t->ifd[i].byte_counts_num = t->ifd[i].de[j].num;
                    t->ifd[i].strip_byte_counts = calloc(t->ifd[i].de[j].num + 1, sizeof(uint32_t));
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], t->ifd[i].strip_byte_counts,
                                     t->ifd[i].de[j].num);
                    break;
                case TID_PLANARCONFIGURATION:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].pixel_store, 1);
                    break;
                case TID_PHOTOMETRICINTERPRETATION:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].metric, 1);
                    break;
                case TID_NEWSUBFILETYPE:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].subfile, 1);
                    VDBG(tiff, "subfile %d", t->ifd[i].subfile);
                    break;
                case TID_PREDICTOR:
                    read_int_from_de(t->ifh.byteorder, &t->ifd[i].de[j], &t->ifd[i].predictor, 1);
                    VDBG(tiff, "TID_PREDICTOR %d", t->ifd[i].predictor);
                    break;
                case TID_IMAGEDESCRIPTION:
                    read_string_from_de(t->ifh.byteorder, &t->ifd[i].de[j],
                                        t->ifd[i].description);
                    break;
                default:
                    VDBG(tiff, "TAG %d TYPE %d", t->ifd[i].de[j].tag, t->ifd[i].de[j].type);
                    break;
            }
        }
    }
}


static struct pic*
TIFF_load(const char *filename, int skip_flag UNUSED)
{
    struct pic *p = pic_alloc(sizeof(TIFF));
    TIFF *t = p->pic;
    t->ifd = NULL;
    FILE *f = mfile_open(filename);
    p->pic = t;
    p->depth = 32;
    FFREAD_IGNORE(&t->ifh, sizeof(struct tiff_file_header), 1, f);
    BYTEORDER(t->ifh.version);
    BYTEORDER(t->ifh.start_offset);
    fseek(f, t->ifh.start_offset, SEEK_SET);
    read_ifd(t, f);

    tiff_compose_image_from_de(t);

    read_image_data(t, f);

    fclose(f);
    /* the rows are padded to a multiple of 4 pixels, but that is only the
     * pitch; the picture is as wide as the IFD says */
    p->width = t->ifd[0].width;
    p->height = t->ifd[0].height;
    p->pitch = pic_pitch(t->ifd[0].width, p->depth, 4);
    p->pixels = t->ifd[0].data;
    p->format = CS_PIXELFORMAT_RGB888;
    return p;
}

static void 
TIFF_free(struct pic * p)
{
    TIFF * t = (TIFF *)p->pic;

    for(int i = 0; i < t->ifd_num; i ++){
        for(int j = 0; j < t->ifd[i].num; j++) {
            if (t->ifd[i].de[j].value)
                free(t->ifd[i].de[j].value);
        }
        free(t->ifd[i].de);
        free(t->ifd[i].strip_offsets);
        free(t->ifd[i].strip_byte_counts);
        if (t->ifd[i].data)
            free(t->ifd[i].data);
    }
    if (t->ifd)
        free(t->ifd);

    pic_free(p);
}

static void
TIFF_info(FILE *f, struct pic* p)
{
    TIFF * t = (TIFF *)p->pic;
    fprintf(f, "TIFF file format:\n");
    fprintf(f, "\tbyte order: %s\n", t->ifh.byteorder == 0x4D4D ? 
                    "big endian": "little endian");
    fprintf(f, "\tIFD num: %d\n", t->ifd_num);
    for(int n = 0; n < t->ifd_num; n ++) {
        fprintf(f, "----------------------------------\n");
        fprintf(f, "\t%dth IFD: DE num %d\n", n, t->ifd[n].num);
        fprintf(f, "\t%dth IFD: width %d, height %d, depth %d, compression %d\n",
            n, t->ifd[n].width, t->ifd[n].height, t->ifd[n].depth, t->ifd[n].compression);
        fprintf(f, "\t%dth IFD: orientation %d, bitorder %d, pixel store as %d, metric %d\n",
            n, t->ifd[n].orientation, t->ifd[n].bit_order, t->ifd[n].pixel_store, t->ifd[n].metric);
        fprintf(f, "\t%dth IFD: bitpersample %d, %d, %d, rows_per_strip %d\n", n, t->ifd[n].bitpersample[0],
            t->ifd[n].bitpersample[1],t->ifd[n].bitpersample[2], t->ifd[n].rows_per_strip);
        fprintf(f, "\t%dth IFD: predictor %d\n", n, t->ifd[n].predictor);
        fprintf(f, "\t%dth IFD: %s\n", n, ((t->ifd[n].description[0] == '\0')? "":t->ifd[n].description));
        /* a file may carry offsets without byte counts (or the reverse) */
        for(uint32_t i = 0; t->ifd[n].strip_offsets && t->ifd[n].strip_byte_counts &&
                            i < t->ifd[n].strips_num && i < t->ifd[n].byte_counts_num; i ++) {
            fprintf(f, "\tstrip offset: %u, bytes %u\n", t->ifd[n].strip_offsets[i], t->ifd[n].strip_byte_counts[i]);
        }
    }
    fprintf(f, "\n");
}

/* ------------------------------------------------------------ encoder */

struct tiff_wbuf {
    uint8_t *p;
    size_t n, cap;
};

static int
tw_reserve(struct tiff_wbuf *w, size_t more)
{
    if (w->n + more <= w->cap) {
        return 0;
    }
    size_t cap = w->cap ? w->cap : 4096;
    while (cap < w->n + more) {
        cap *= 2;
    }
    uint8_t *p = realloc(w->p, cap);
    if (!p) {
        return -1;
    }
    w->p = p;
    w->cap = cap;
    return 0;
}

/* one IFD entry; a value of at most 4 bytes is stored in the entry, a
 * longer one at ext, which the caller has already written */
static void
tw_entry(uint8_t *e, uint16_t tag, uint16_t type, uint32_t num, uint32_t val)
{
    wr_le16(e, tag);
    wr_le16(e + 2, type);
    wr_le32(e + 4, num);
    if (type == TAG_SHORT && num == 1) {
        wr_le32(e + 8, val & 0xFFFF);
    } else {
        wr_le32(e + 8, val);
    }
}

/* Write a little-endian baseline TIFF: 8 bit RGB (RGBA with unassociated
 * alpha when some pixel is translucent), chunky, LZW compressed with the
 * horizontal predictor, in strips of about 8 KiB as libtiff writes them. */
/* One RGB row has to fit a strip; TIFF_encode() checks again with alpha. */
static int
TIFF_check(int width, int height UNUSED)
{
    if ((size_t)width * 3 > (1u << 30)) {
        VERR(tiff, "rows of %d pixels are too wide", width);
        return -EINVAL;
    }
    return 0;
}

static int
TIFF_encode(const struct enc_image *im, FILE *f)
{
    const uint8_t *bgra = im->bgra;
    const uint32_t w = (uint32_t)im->width, h = (uint32_t)im->height;
    uint32_t spp = 3;
    for (size_t i = 0; i < (size_t)w * h; i++) {
        if (bgra[4 * i + 3] != 0xFF) {
            spp = 4;
            break;
        }
    }
    size_t row_len = (size_t)w * spp;
    uint32_t rps = (uint32_t)(8192 / row_len);
    rps = rps < 1 ? 1 : rps > h ? h : rps;
    uint32_t nstrips = (h + rps - 1) / rps;
    size_t strip_raw = row_len * rps;
    if (strip_raw > (1u << 30)) {
        VERR(tiff, "rows of %u pixels are too wide", w);
        return -EINVAL;
    }
    uint32_t *offs = calloc(nstrips, sizeof(uint32_t));
    uint32_t *cnts = calloc(nstrips, sizeof(uint32_t));
    uint8_t *raw = malloc(strip_raw);
    size_t zcap = strip_raw * 3 / 2 + 16;
    struct tiff_wbuf out = {NULL, 0, 0};
    int ok = offs && cnts && raw && tw_reserve(&out, 8) == 0;
    if (ok) {
        memcpy(out.p, "II*\0\0\0\0\0", 8);    /* IFD offset patched below */
        out.n = 8;
    }

    for (uint32_t s = 0; ok && s < nstrips; s++) {
        uint32_t y0 = s * rps, rows = h - y0 < rps ? h - y0 : rps;
        for (uint32_t y = 0; y < rows; y++) {
            const uint8_t *src = bgra + (size_t)(y0 + y) * w * 4;
            uint8_t *d = raw + (size_t)y * row_len;
            for (uint32_t x = 0; x < w; x++, src += 4, d += spp) {
                d[0] = src[2];
                d[1] = src[1];
                d[2] = src[0];
                if (spp == 4) {
                    d[3] = src[3];
                }
            }
            /* predictor 2: each sample minus the same sample to its left,
             * from the right so the left values are still the originals */
            d = raw + (size_t)y * row_len;
            for (size_t i = row_len - 1; i >= spp; i--) {
                d[i] = (uint8_t)(d[i] - d[i - spp]);
            }
        }
        if (out.n > UINT32_MAX - zcap - 1 || tw_reserve(&out, zcap + 1) != 0) {
            ok = 0;
            break;
        }
        int z = lzw_encode_tiff(raw, (int)(row_len * rows), out.p + out.n,
                                (int)zcap);
        if (z < 0) {
            ok = 0;
            break;
        }
        offs[s] = (uint32_t)out.n;
        cnts[s] = (uint32_t)z;
        out.n += (size_t)z;
        if (out.n & 1) {
            out.p[out.n++] = 0;    /* keep the next value word aligned */
        }
    }

    /* the out-of-line values: BitsPerSample, the resolutions and, for more
     * than one strip, the offsets and byte counts */
    enum { NTAGS_MAX = 15 };
    size_t ext = (size_t)spp * 2 + 8 + (nstrips > 1 ? (size_t)nstrips * 8 : 0);
    if (ok && (tw_reserve(&out, ext + 2 + NTAGS_MAX * 12 + 4) != 0 ||
               out.n + ext + 2 + NTAGS_MAX * 12 + 4 > UINT32_MAX)) {
        ok = 0;
    }
    if (ok) {
        uint32_t bps_at = (uint32_t)out.n;
        for (uint32_t i = 0; i < spp; i++) {
            wr_le16(out.p + out.n, 8);
            out.n += 2;
        }
        uint32_t res_at = (uint32_t)out.n;
        wr_le32(out.p + out.n, 72);
        wr_le32(out.p + out.n + 4, 1);
        out.n += 8;    /* X and Y resolution share the one 72/1 */
        uint32_t offs_at = offs[0], cnts_at = cnts[0];
        if (nstrips > 1) {
            offs_at = (uint32_t)out.n;
            for (uint32_t i = 0; i < nstrips; i++, out.n += 4) {
                wr_le32(out.p + out.n, offs[i]);
            }
            cnts_at = (uint32_t)out.n;
            for (uint32_t i = 0; i < nstrips; i++, out.n += 4) {
                wr_le32(out.p + out.n, cnts[i]);
            }
        }

        wr_le32(out.p + 4, (uint32_t)out.n);
        uint8_t *ifd = out.p + out.n;
        uint8_t *e = ifd + 2;
        /* entries in ascending tag order, as TIFF requires */
        tw_entry(e, TID_IMAGEWIDTH, TAG_LONG, 1, w), e += 12;
        tw_entry(e, TID_IMAGEHEIGHT, TAG_LONG, 1, h), e += 12;
        tw_entry(e, TID_BITSPERSAMPLE, TAG_SHORT, spp, bps_at), e += 12;
        tw_entry(e, TID_COMPRESSION, TAG_SHORT, 1, COMPRESSION_LZW), e += 12;
        tw_entry(e, TID_PHOTOMETRICINTERPRETATION, TAG_SHORT, 1, METRIC_RGB), e += 12;
        tw_entry(e, TID_STRIPOFFSETS, TAG_LONG, nstrips, offs_at), e += 12;
        tw_entry(e, TID_SAMPLESPERPIXEL, TAG_SHORT, 1, spp), e += 12;
        tw_entry(e, TID_ROWSPERSTRIP, TAG_LONG, 1, rps), e += 12;
        tw_entry(e, TID_STRIPBYTECOUNTS, TAG_LONG, nstrips, cnts_at), e += 12;
        tw_entry(e, TID_XRESOLUTION, TAG_RATIONAL, 1, res_at), e += 12;
        tw_entry(e, TID_YRESOLUTION, TAG_RATIONAL, 1, res_at), e += 12;
        tw_entry(e, TID_PLANARCONFIGURATION, TAG_SHORT, 1, 1), e += 12;
        tw_entry(e, TID_RESOLUTION_UNIT, TAG_SHORT, 1, 2), e += 12;
        tw_entry(e, TID_PREDICTOR, TAG_SHORT, 1, 2), e += 12;
        if (spp == 4) {
            /* 2: unassociated alpha */
            tw_entry(e, TID_EXTRASAMPLES, TAG_SHORT, 1, 2), e += 12;
        }
        wr_le16(ifd, (uint32_t)((e - ifd - 2) / 12));
        wr_le32(e, 0);    /* no next IFD */
        out.n = (size_t)(e + 4 - out.p);
    }

    ok = ok && fwrite(out.p, out.n, 1, f) == 1;
    free(out.p);
    free(raw);
    free(offs);
    free(cnts);
    return ok ? 0 : -EIO;
}

static struct file_ops tiff_ops = {
    .name = "TIFF",
    .alias = "TIF",
    .probe = TIFF_probe,
    .load = TIFF_load,
    .free = TIFF_free,
    .info = TIFF_info,
    .encode = TIFF_encode,
    .check = TIFF_check,
};

void 
TIFF_init(void)
{
    file_ops_register(&tiff_ops);
}
