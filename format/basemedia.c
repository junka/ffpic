#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <inttypes.h>

#include "byteorder.h"
#include "basemedia.h"
#include "utils.h"

#include "vlog.h"

VLOG_REGISTER(basemedia, DEBUG)

uint8_t
read_u8(FILE *f)
{
    return (uint8_t)fgetc(f);
}

/* The bytes must be consumed one statement at a time: or-ing several fgetc
 * calls into a single expression leaves their order unsequenced, so the
 * compiler may read the bytes back to front. */
uint16_t
read_u16(FILE *f)
{
    uint32_t a = (uint32_t)fgetc(f);
    a = (a << 8) | (uint32_t)fgetc(f);
    return (uint16_t)a;
}

uint32_t
read_u32(FILE *f)
{
    uint32_t a = (uint32_t)fgetc(f);
    a = (a << 8) | (uint32_t)fgetc(f);
    a = (a << 8) | (uint32_t)fgetc(f);
    a = (a << 8) | (uint32_t)fgetc(f);
    return a;
}

uint64_t
read_u64(FILE *f)
{
    uint64_t a;
    if (fread(&a, 8, 1, f)!= 1) {
        return -1;
    }
    a = SWAP(a);
    return a;
}

/**
 aligned(8) class Box (unsigned int(32) boxtype, 
    optional unsigned int(8)[16] extended_type) { 
    unsigned int(32) size; 
    unsigned int(32) type = boxtype; 
    if (size==1) { 
        unsigned int(64) largesize; 
    } else if (size==0) { 
        // box extends to end of file 
    }
    if (boxtype==‘uuid’) { 
        unsigned int(8)[16] usertype = extended_type;
    }
 }*/
uint32_t
read_box(FILE *f, void * d)
{
    struct box* b = (struct box*)d;
    b->size = read_u32(f);
    FFREAD(&b->type, 4, 1, f);
    if (b->size == 1) {
        //large size
        b->size = read_u64(f);
    } else if (b->size == 0) {
        // last box, read to end of file
        size_t cur = ftell(f);
        fseek(f, 0, SEEK_END);
        size_t end = ftell(f);
        fseek(f, cur, SEEK_SET);
        b->size = end - cur + 8;
    }
    return b->type;
}

/* A count read from a box says how many entries follow it, and no more than
 * the rest of the file can hold are real.  Clamping to that keeps a damaged
 * count from driving a huge allocation, or a loop that spends minutes
 * "reading" zeros past EOF.  A valid file is never affected. */
static uint32_t
fit_count(FILE *f, const char *what, uint64_t count, size_t entry_bytes)
{
    long cur = ftell(f);
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    fseek(f, cur, SEEK_SET);
    uint64_t left = (cur >= 0 && end > cur) ? (uint64_t)(end - cur) : 0;
    uint64_t max = left / (entry_bytes ? entry_bytes : 1);
    (void)what;   /* only the error log uses it */
    if (count > max) {
        VERR(basemedia, "%s: %" PRIu64 " entries, the file has room for %" PRIu64,
             what, count, max);
        return (uint32_t)max;
    }
    return (uint32_t)count;
}

uint32_t
probe_box(FILE *f, void *d)
{
    struct box *b = (struct box *)d;
    b->size = read_u32(f);
    FFREAD(&b->type, 4, 1, f);
    if (b->size == 1) {
        // large size
        b->size = read_u64(f);
        fseek(f, -8, SEEK_CUR);
    } else if (b->size == 0) {
        // last box, read to end of file
        size_t cur = ftell(f);
        fseek(f, 0, SEEK_END);
        size_t end = ftell(f);
        fseek(f, cur, SEEK_SET);
        b->size = end - cur + 8;
    }
    fseek(f, -8, SEEK_CUR);
    /* sanity: a valid box must be at least 8 bytes and not run past EOF */
    int64_t cur_pos = ftell(f);
    fseek(f, 0, SEEK_END);
    int64_t end_pos = ftell(f);
    fseek(f, cur_pos, SEEK_SET);
    if (b->size < 8 || (int64_t)b->size > end_pos - cur_pos) {
        b->size = 0;
        return 0;
    }
    return b->type;
}

uint32_t
read_full_box(FILE *f, void * d)
{
    uint32_t type = read_box(f, d);
    struct full_box* b = (struct full_box*)d;
    b->version = fgetc(f);
    uint32_t flags = read_u16(f);
    b->flags = (flags << 8) | (uint32_t)fgetc(f);
    return type;
}


int
read_ftyp(FILE *f, void *d)
{
    struct ftyp_box *ftyp = (struct ftyp_box*)d;

    FFREAD(ftyp, 12, 1, f);
    ftyp->size = SWAP(ftyp->size);
    VDBG(basemedia, "size %d, %s", ftyp->size, type2name(ftyp->major_brand));
    if (ftyp->size > 12) {
        ftyp->compatible_brands = malloc(((ftyp->size - 12)));
        FFREAD(ftyp->compatible_brands, 4, ((ftyp->size - 12)>>2), f);
    }
    return ftyp->size;
}

void 
print_box(FILE *f, void *d)
{
    struct box *b = (struct box *) d;
    if (b->size || b->type)
        fprintf(f, "\"%s\":%" PRIu64 "", UINT2TYPE(b->type), b->size);
}


int
read_mvhd_box(FILE *f, struct mvhd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('m', 'v', 'h', 'd'));
    VDBG(basemedia, "mvhd size %" PRIu64 ", version %d", b->size, b->version);
    if (b->version == 0) {
        b->ctime = read_u32(f);
        b->mtime = read_u32(f);
        b->timescale = read_u32(f);
        b->duration = read_u32(f);
    } else if (b->version == 1) {
        b->ctime = read_u64(f);
        b->mtime = read_u64(f);
        b->timescale = read_u32(f);
        b->duration = read_u64(f);
    }

    b->rate = read_u32(f);
    b->volume = read_u16(f);
    b->reserved = read_u16(f);
    FFREAD(b->rsd, 4, 2, f);
    FFREAD(b->matrix, 4, 9, f);
    FFREAD(b->pre_defined, 4, 6, f);
    b->next_track_id = read_u32(f);
    VDBG(basemedia, "rate %d, volume %d, trak_id %d", b->rate, b->volume, b->next_track_id);
    return b->size;
}


int
read_hdlr_box(FILE *f, struct hdlr_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('h', 'd', 'l', 'r'));
    VDBG(basemedia, "HDLR: size %"PRIu64"", b->size);
    b->pre_defined = read_u32(f);
    FFREAD(&b->handler_type, 4, 1, f);
    FFREAD(b->reserved, 4, 3, f);
    if (b->size > 32) {
        /* the name is meant to be NUL terminated but a file need not be;
         * keep one extra byte so it is always safe to print */
        b->name = calloc(1, b->size - 32 + 1);
        if (!b->name) {
            return -ENOMEM;
        }
        FFREAD(b->name, 1, b->size - 32, f);
    } else {
        fseek(f, 1, SEEK_CUR);
        b->name = NULL;
    }
    return b->size;
}

int
read_iloc_box(FILE *f, struct iloc_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'l', 'o', 'c'));
    uint8_t a = read_u8(f);
    b->offset_size = a >> 4;
    b->length_size = a & 0xf;
    a = read_u8(f);
    b->base_offset_size = a >> 4;
    b->index_size = a & 0xf;

    /* item_count is 32 bits from version 2 on; nothing here indexes more
     * than 16 bits worth of items, so a larger count is refused */
    uint32_t count = b->version < 2 ? read_u16(f) : read_u32(f);
    if (count > UINT16_MAX) {
        VERR(basemedia, "iloc: %u items is more than supported", count);
        count = 0;
    }
    /* every item carries at least its id, data_reference_index and
     * extent_count */
    b->item_count = (uint16_t)fit_count(f, "iloc items", count,
                                        (b->version < 2 ? 2 : 4) + 2 + 2);
    VDBG(basemedia, "iloc: item count %d", b->item_count);

    b->items = calloc(b->item_count ? b->item_count : 1, sizeof(struct item_location));
    if (!b->items) {
        b->item_count = 0;
        return b->size;
    }
    for (int i = 0; i < b->item_count; i ++) {
        if (b->version < 2) {
            b->items[i].item_id = read_u16(f);
        } else {
            b->items[i].item_id = read_u32(f);
        }
        if (b->version == 1 || b->version == 2) {
            b->items[i].construct_method = read_u16(f);
        }
        b->items[i].data_ref_id = read_u16(f);
        if (b->base_offset_size == 4) {
            b->items[i].base_offset =  read_u32(f);
        } else if (b->base_offset_size == 8) {
            b->items[i].base_offset =  read_u64(f);
        }
        b->items[i].extent_count = (uint16_t)fit_count(f, "iloc extents",
            read_u16(f), b->offset_size + b->length_size +
            ((b->version == 1 || b->version == 2) ? b->index_size : 0));
        b->items[i].extents = calloc(b->items[i].extent_count ? b->items[i].extent_count : 1,
                                     sizeof(struct item_extent));
        if (!b->items[i].extents) {
            b->items[i].extent_count = 0;
            b->item_count = (uint16_t)(i + 1);
            break;
        }
        for (int j = 0; j < b->items[i].extent_count; j ++) {
            if ((b->version == 1 || b->version == 2) && b->index_size > 0) {
                if (b->index_size == 4) {
                    b->items[i].extents[j].extent_index = read_u32(f);
                } else if (b->index_size == 8) {
                    b->items[i].extents[j].extent_index = read_u64(f);
                } 
            }
            if (b->offset_size == 4) {
                b->items[i].extents[j].extent_offset = read_u32(f);
            } else if (b->offset_size == 8) {
                b->items[i].extents[j].extent_offset = read_u64(f);
            }
            if (b->length_size == 4) {
                b->items[i].extents[j].extent_length = read_u32(f);
            } else if (b->length_size == 8) {
                b->items[i].extents[j].extent_length = read_u64(f);
            }
        }
    }
    return b->size;
}

int
read_pitm_box(FILE *f, struct pitm_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('p', 'i', 't', 'm'));
    b->item_id = b->version ? read_u32(f) : read_u16(f);
    VDBG(basemedia, "PITM: primary %d", b->item_id);
    return b->size;
}

/* read a NUL terminated string, one pass with a growing buffer. End of file
 * ends the string as well, so a truncated file cannot spin the loop forever
 * the way the old count-then-rewind version did. Returns the stored length
 * including the terminator, or -1 when the buffer cannot be allocated. */
int
read_till_null(FILE *f, char **str)
{
    size_t cap = 64;
    size_t len = 0;
    char *buf;
    int c;

    *str = NULL;
    buf = malloc(cap);
    if (buf == NULL) {
        return -1;
    }
    while ((c = fgetc(f)) != '\0' && c != EOF) {
        if (len + 1 == cap) {
            char *nb = realloc(buf, cap * 2);
            if (nb == NULL) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap *= 2;
        }
        buf[len++] = (char)c;
    }
    buf[len] = '\0';
    *str = buf;
    return (int)len + 1;
}

static int
read_infe_box(FILE *f, struct infe_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'n', 'f', 'e'));
    if (b->version == 0 || b->version == 1) {
        b->item_id = read_u16(f);
        b->item_protection_index = read_u16(f);
        read_till_null(f, &b->item_name);
        read_till_null(f, &b->content_type);
        read_till_null(f, &b->content_encoding);
    }
    if (b->version == 1) {
        FFREAD(&b->item_type, 4, 1, f);
    } else if (b->version >= 2) {
        if (b->version == 2) {
            b->item_id = read_u16(f);
        } else if (b->version == 3) {
            b->item_id = read_u32(f);
        }
        b->item_protection_index = read_u16(f);
        FFREAD(&b->item_type, 4, 1, f);
        int64_t l = read_till_null(f, &b->item_name);
        VDBG(basemedia, "infe name %s, type %s, id %d", b->item_name, type2name(b->item_type), b->item_id);
        if (b->item_type == TYPE2UINT("mime")) {
            read_till_null(f, &b->content_type);
            read_till_null(f, &b->content_encoding);
            // fgetc(f);
        } else if (b->item_type == TYPE2UINT("uri ")) {
            read_till_null(f, &b->content_type);
        } else {
            if (((int64_t)b->size - 20 > l) && b->version == 2) {
                fseek(f, b->size - 20 -l, SEEK_CUR);
            } else if (((int64_t)b->size > 22 + l) && b->version == 3) {
                fseek(f, b->size - 22 -l, SEEK_CUR);
            }
        }
    }
    return b->size;
}

int
read_iinf_box(FILE *f, struct iinf_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'i', 'n', 'f'));
    if (b->version > 0) {
        b->entry_count = read_u32(f);
    } else {
        b->entry_count = read_u16(f);
    }
    b->entry_count = fit_count(f, "iinf", b->entry_count, 12);
    b->item_infos = calloc(b->entry_count, sizeof(struct infe_box));
    VDBG(basemedia, "IINF: entry_count %d", b->entry_count);
    for (uint32_t i = 0; i < b->entry_count; i ++) {
        /* the entries are back to back infe boxes; stop at the first one
         * that is not, rather than parse whatever is there as one */
        struct box c;
        long pos = ftell(f);
        if (probe_box(f, &c) != FOURCC2UINT('i', 'n', 'f', 'e')) {
            VERR(basemedia, "IINF: entry %u of %u is not an infe box", i,
                 b->entry_count);
            b->entry_count = i;
            break;
        }
        read_infe_box(f, b->item_infos + i);
        fseek(f, pos + (long)c.size, SEEK_SET);
    }
    return b->size;
}

static int
read_frma_box(FILE *f, struct frma_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('f', 'r', 'm', 'a'));
    b->data_format = read_u32(f);
    return b->size;
}

static int
read_schm_box(FILE *f, struct schm_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 'c', 'h', 'm'));
    b->scheme_type = read_u32(f);
    b->scheme_version = read_u32(f);
    b->scheme_uri = malloc(b->size - 20);
    FFREAD(b->scheme_uri, 1, b->size - 20, f);
    return b->size;
}

int
read_sinf_box(FILE *f, struct sinf_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('s', 'i', 'n', 'f'));
    read_frma_box(f, &b->original_format);

    // fread(&b->IPMP_descriptors, 12, 1, f);
    // b->IPMP_descriptors.size = SWAP(b->IPMP_descriptors.size);
    // b->IPMP_descriptors.ipmp_descs = malloc(b->IPMP_descriptors.size - 12);
    // fread(b->IPMP_descriptors.ipmp_descs, b->IPMP_descriptors.size - 12, 1, f);
    read_schm_box(f,&b->scheme_type_box);

    return b->size;
}

static int
read_itemtype_box(FILE *f, struct itemtype_ref_box *b, int version)
{
    read_box(f, b);
    if (version == 0) {
        b->from_item_id = read_u16(f);
    } else if (version == 1) {
        b->from_item_id = read_u32(f);
    }
    b->ref_count = (uint16_t)fit_count(f, "iref", read_u16(f), version ? 4 : 2);
    VDBG(basemedia, "from_item_id %d, itemtype count %d",
           b->from_item_id, b->ref_count);
    b->to_item_ids = calloc(b->ref_count, sizeof(uint32_t));
    for (uint16_t i = 0; i < b->ref_count; i ++) {
        if (version == 0) {
            b->to_item_ids[i] = read_u16(f);
        } else if (version == 1) {
            b->to_item_ids[i] = read_u32(f);
        }
        VDBG(basemedia, "itemtype to_item_ids %d", b->to_item_ids[i]);
    }

    return b->size;
}

int
read_iref_box(FILE *f, struct iref_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'r', 'e', 'f'));
    /* walk the child boxes by their own declared sizes and stop at the first
     * one that is too short or overruns the iref box: counting down a size
     * that a lying child overshoots never reaches zero */
    int64_t end = (int64_t)ftell(f) + (b->size > 12 ? (int64_t)b->size - 12 : 0);

    while ((int64_t)ftell(f) + 8 <= end && !feof(f)) {
        int64_t pos = ftell(f);
        struct itemtype_ref_box *refs = realloc(
            b->refs, sizeof(struct itemtype_ref_box) * (b->refs_count + 1));
        if (!refs) {
            break;
        }
        b->refs = refs;
        struct itemtype_ref_box *r = b->refs + b->refs_count;
        memset(r, 0, sizeof(*r));
        read_itemtype_box(f, r, b->version);
        b->refs_count++;
        if (r->size < 8 || pos + (int64_t)r->size > end) {
            break;
        }
        fseek(f, (long)(pos + r->size), SEEK_SET);
    }
    fseek(f, (long)end, SEEK_SET);
    return b->size;
}



static int
read_ispe_box(FILE *f, struct ispe_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 's', 'p', 'e'));
    b->image_width = read_u32(f);
    b->image_height = read_u32(f);
    VDBG(basemedia, "ISPE: width %d, height %d", b->image_width, b->image_height);
    return b->size;
}

static int
read_pixi_box(FILE *f, struct pixi_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('p', 'i', 'x', 'i'));
    b->num_channels = read_u8(f);
    b->bits_per_channel = malloc(b->num_channels);
    FFREAD(b->bits_per_channel, 1, b->num_channels, f);
    VDBG(basemedia, "PIXI: num channels %d", b->num_channels);
    return b->size;
}

int
read_colr_box(FILE *f, struct colr_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('c', 'o', 'l', 'r'));
    FFREAD(&b->color_type, 4, 1, f);
    VDBG(basemedia, "COLR: %s", type2name(b->color_type));
    if (b->color_type == FOURCC2UINT('n', 'c', 'l', 'x')) {
        // on screen colors
        b->color_primaries = read_u16(f);
        b->transfer_characteristics = read_u16(f);
        b->matrix_coefficients = read_u16(f);
        b->full_range_flag = fgetc(f) >> 7;
    } else if (b->color_type == FOURCC2UINT('r', 'I', 'C', 'C') ||
               b->color_type == FOURCC2UINT('p', 'r', 'o', 'f')) {
        /* ICC profile, kept for the colour management step */
        int64_t len = (int64_t)b->size - 4 - 8;
        VDBG(basemedia, "profile len %" PRId64, len);
        if (len > 0) {
            b->icc_data = malloc((size_t)len);
            if (!b->icc_data ||
                fread(b->icc_data, 1, (size_t)len, f) != (size_t)len) {
                free(b->icc_data);
                b->icc_data = NULL;
                return b->size;
            }
            b->icc_len = (uint32_t)len;
        }
    }
    return b->size;
}

int read_auxc_box(FILE *f, struct auxC_box *b) {

    FFREAD_BOX_FULL(b, f, FOURCC2UINT('a', 'u', 'x', 'C'));
    int l = read_till_null(f, &b->aux_type);
    /* what is left of the box after its header and the type string */
    if (l < 0 || b->size < (uint64_t)l + 12 || b->size - l - 12 > (1u << 20)) {
        return -EINVAL;
    }
    size_t rest = (size_t)(b->size - l - 12);
    b->aux_subtype = malloc(rest ? rest : 1);
    if (!b->aux_subtype) {
        return -ENOMEM;
    }
    VDBG(basemedia, "aux_type %s", b->aux_type);
    FFREAD(b->aux_subtype, 1, rest, f);
    // VDBG(heif, "aux_subtype %s", b->aux_subtype);
    return b->size;
}

int
read_clap_box(FILE *f, struct clap_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('c', 'l', 'a', 'p'));
    b->cleanApertureWidthN = (int32_t)read_u32(f);
    b->cleanApertureWidthD = (int32_t)read_u32(f);
    b->cleanApertureHeightN = (int32_t)read_u32(f);
    b->cleanApertureHeightD = (int32_t)read_u32(f);
    b->horizOffN = (int32_t)read_u32(f);
    b->horizOffD = (int32_t)read_u32(f);
    b->vertOffN = (int32_t)read_u32(f);
    b->vertOffD = (int32_t)read_u32(f);
    return b->size;
}

int
read_irot_box(FILE *f, struct irot_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('i', 'r', 'o', 't'));
    b->angle = read_u8(f) & 0x3;
    return b->size;
}

int
read_imir_box(FILE *f, struct imir_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('i', 'm', 'i', 'r'));
    b->axis = read_u8(f) & 0x1;
    return b->size;
}

int
read_pasp_box(FILE *f, struct pasp_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('p', 'a', 's', 'p'));
    b->hSpacing = read_u32(f);
    b->vSpacing = read_u32(f);
    return b->size;
}

extern int read_hvcc_box(FILE *f, struct box **bn);
extern int read_av1c_box(FILE *f, struct box **bn);
extern void free_av1c_box(void *box);

static int
read_ipco_box(FILE *f, struct ipco_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('i', 'p', 'c', 'o'));
    int64_t s = b->size - 8;
    int n = 0;
    VDBG(basemedia, "IPCO: total length %" PRIu64 "", s);
    while (s > 0) {
        struct box p;
        struct box *cc = NULL;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "IPCO: type %s, size %" PRIu64 "", UINT2TYPE(type), p.size);
        if (p.size < 8 || (int64_t)p.size > s) {
            break;
        }
        if (n >= (int)(sizeof(b->property) / sizeof(b->property[0]))) {
            s -= (p.size);
            fseek(f, p.size, SEEK_CUR);
            continue;
        }
        switch (type) {
            case FOURCC2UINT('h', 'v', 'c', 'C'):
                s -= read_hvcc_box(f, &cc);
                b->property[n++] = cc;
                break;
            case FOURCC2UINT('a', 'v', '1', 'C'):
                s -= read_av1c_box(f, &cc);
                b->property[n++] = cc;
                break;
            case FOURCC2UINT('i', 's', 'p', 'e'):
                cc = calloc(1, sizeof(struct ispe_box));
                s -= read_ispe_box(f, (struct ispe_box *)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('p', 'i', 'x', 'i'):
                cc = calloc(1, sizeof(struct pixi_box));
                s -= read_pixi_box(f, (struct pixi_box *)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('c', 'o', 'l', 'r'):
                cc = calloc(1, sizeof(struct colr_box));
                s -= read_colr_box(f, (struct colr_box *)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('a', 'u', 'x', 'C'):
                cc = calloc(1, sizeof(struct auxC_box));
                s -= read_auxc_box(f, (struct auxC_box *)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('c', 'l', 'a', 'p'):
                cc = calloc(1, sizeof(struct clap_box));
                s -= read_clap_box(f, (struct clap_box*)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('i', 'r', 'o', 't'):
                cc = calloc(1, sizeof(struct irot_box));
                s -= read_irot_box(f, (struct irot_box*)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('i', 'm', 'i', 'r'):
                cc = calloc(1, sizeof(struct imir_box));
                s -= read_imir_box(f, (struct imir_box*)cc);
                b->property[n++] = (struct box *)cc;
                break;
            case FOURCC2UINT('p', 'a', 's', 'p'):
                cc = calloc(1, sizeof(struct pasp_box));
                s -= read_pasp_box(f, (struct pasp_box*)cc);
                b->property[n++] = (struct box *)cc;
                break;
            default:
                /* ipma associations index every box in this container, so a
                 * property we do not decode still has to take its slot */
                cc = calloc(1, sizeof(struct box));
                if (cc) {
                    cc->size = p.size;
                    cc->type = type;
                    b->property[n++] = cc;
                }
                s -= (p.size);
                fseek(f, p.size, SEEK_CUR);
                break;
        }
    }
    b->n_property = n;
    VDBG(basemedia, "IPCO: property %d", b->n_property);
    return b->size;
}

static int
read_ipma_box(FILE *f, struct ipma_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'p', 'm', 'a'));
    /* every read stays inside the box: a damaged count must not walk the
     * rest of the file as associations */
    long end = ftell(f) - 12 + (long)b->size;
    int id_bytes = b->version < 1 ? 2 : 4;
    int idx_bytes = (b->flags & 0x1) ? 2 : 1;
    long left = end - ftell(f) - 4;
    b->entry_count = fit_count(f, "ipma", read_u32(f), (size_t)id_bytes + 1);
    if (left < 0 || b->size < 16) {
        b->entry_count = 0;
    } else if (b->entry_count > (uint64_t)left / (id_bytes + 1)) {
        b->entry_count = (uint32_t)(left / (id_bytes + 1));
    }
    b->entries = calloc(b->entry_count ? b->entry_count : 1, sizeof(struct ipma_item));
    if (!b->entries) {
        b->entry_count = 0;
    }
    VDBG(basemedia, "IPMA: entry_count %d", b->entry_count);
    for (uint32_t i = 0; i < b->entry_count; i ++) {
        if (left < id_bytes + 1) {
            b->entry_count = i;
            break;
        }
        if (b->version < 1) {
            b->entries[i].item_id = read_u16(f);
        } else {
            b->entries[i].item_id = read_u32(f);
        }
        b->entries[i].association_count = read_u8(f);
        left -= id_bytes + 1;
        if (b->entries[i].association_count > left / idx_bytes) {
            VERR(basemedia, "ipma: item %u has %d associations, the box has "
                 "room for %ld", b->entries[i].item_id,
                 b->entries[i].association_count, left / idx_bytes);
            b->entries[i].association_count = (uint8_t)(left / idx_bytes);
        }
        left -= (long)b->entries[i].association_count * idx_bytes;
        VDBG(basemedia, "IPMA: item_id %d, association_count %d", b->entries[i].item_id, b->entries[i].association_count);
        b->entries[i].property_index = calloc(b->entries[i].association_count, 2);
        if (!b->entries[i].property_index) {
            b->entries[i].association_count = 0;
        }
        for (int j = 0; j < b->entries[i].association_count; j ++) {
            //inculding one bit for essential
            if (b->flags & 0x1) {
                b->entries[i].property_index[j] = read_u16(f);
            } else {
                b->entries[i].property_index[j] = read_u8(f);
                if (b->entries[i].property_index[j] & 0x80) {
                    b->entries[i].property_index[j] =
                        (0x8000 | (b->entries[i].property_index[j] & 0x7F));
                }
            }
            VDBG(basemedia, "IPMA: essential %d, association %d",
                   b->entries[i].property_index[j] >> 15,
                   b->entries[i].property_index[j] & 0x7FFF);
        }
    }
    fseek(f, end, SEEK_SET);
    return b->size;
}

int
read_iprp_box(FILE *f, struct iprp_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('i', 'p', 'r', 'p'));
    int64_t s = b->size - 8;

    while (s > 0) {
        struct box p;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "IPRP: type %s, size %" PRIu64 "", UINT2TYPE(type), p.size);
        if (p.size < 8 || (int64_t)p.size > s) break;
        switch (type) {
            case FOURCC2UINT('i', 'p', 'c', 'o'):
                s -= read_ipco_box(f, &b->ipco);
                break;
            case FOURCC2UINT('i', 'p', 'm', 'a'):
                s -= read_ipma_box(f, &b->ipma);
                break;
            case FOURCC2UINT('i', 's', 'p', 'e'):
                s -= read_ispe_box(f, &b->ispe);
                break;
            case FOURCC2UINT('p', 'i', 'x', 'i'):
                s -= read_pixi_box(f, &b->pixi);
                break;
            default:
                s -= (p.size);
                fseek(f, p.size, SEEK_CUR);
                break;
        }
    }
    return b->size;
}


int
read_mdat_box(FILE *f, struct mdat_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('m', 'd', 'a', 't'));
    VDBG(basemedia, "MDAT: %s, size %" PRIu64 "", type2name(b->type), b->size);
    b->data = malloc(b->size - 8);
    // VDBG(basemedia, "mdat size %d", b->size - 8);
    FFREAD(b->data, 1, b->size - 8, f);
    // hexdump(stdout, "mdat ", "", b->data, 256);
    return b->size;
}

static int
read_ipro_box(FILE *f, struct ipro_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('i', 'p', 'r', 'o'));
    b->protection_count = read_u16(f);
    /* the protection_info boxes carry the scheme; only the count matters
     * when deciding whether an item is encrypted */
    if (b->size > 14) {
        fseek(f, (long)(b->size - 14), SEEK_CUR);
    }
    VDBG(basemedia, "IPRO: protection_count %d", b->protection_count);
    return b->size;
}

int read_dref_box(FILE *f, struct dref_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('d', 'r', 'e', 'f'));
    b->entry_count = fit_count(f, "dref", read_u32(f), 12);
    // VDBG(basemedia, "dinf %d, dref %d, count %d", b->size, b->size, b->entry_count);
    b->entries = calloc(b->entry_count, sizeof(struct DataEntryBox));
    for (int i = 0; i < (int)b->entry_count; i++) {
        FFREAD(b->entries + i, 4, 3, f);
        b->entries[i].size = SWAP(b->entries[i].size);
        // VDBG(basemedia, "data entry size %d, type %s", b->entries[i].size,
        //        type2name(b->entries[i].type));
        if (b->entries[i].type == TYPE2UINT("url ")) {
            b->entries[i].location = malloc(b->entries[i].size - 12);
            // VDBG(basemedia, "%s", b->entries[i].location);
            FFREAD(b->entries[i].location, 1, b->entries[i].size - 12, f);
        } else if (b->entries[i].type == TYPE2UINT("urn ")) {
            b->entries[i].name = malloc(b->entries[i].size - 12);
            FFREAD(b->entries[i].name, 1, b->entries[i].size - 12, f);
        }
    }
    return b->size;
}

int read_dinf_box(FILE *f, struct dinf_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('d', 'i', 'n', 'f'));
    read_dref_box(f, &b->dref);
    return b->size;
}

static int
read_tkhd_box(FILE *f, struct tkhd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('t', 'k', 'h', 'd'));
    if (b->version == 0) {
        b->creation_time = read_u32(f);
        b->modification_time = read_u32(f);
        b->track_id = read_u32(f);
        b->reserved = read_u32(f);
        b->duration = read_u32(f);
    } else {
        b->creation_time = read_u64(f);
        b->modification_time = read_u64(f);
        b->track_id = read_u32(f);
        b->reserved = read_u32(f);
        b->duration = read_u64(f);
    }
    FFREAD(b->rsd, 4, 2, f);
    b->layer = read_u16(f);
    b->alternate_group = read_u16(f);
    b->volume = read_u16(f);
    FFREAD(&b->reserved0, 2, 1, f);
    FFREAD(&b->matrix, 4, 9, f);
    b->width = read_u32(f);
    b->height = read_u32(f);
    VDBG(basemedia, "TKHD: width %f, height %f", fix16_16(b->width),
           fix16_16(b->height));
    return b->size;
}

int read_vmhd_box(FILE *f, struct vmhd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('v', 'm', 'h', 'd'));
    b->graphicsmode = read_u16(f);
    for (int i = 0; i < 3; i++) {
        b->opcolor[i] = read_u16(f);
    }
    return b->size;
}

int
read_mdhd_box(FILE *f, struct mdhd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('m', 'd', 'h', 'd'));
    if (b->version == 0) {
        b->creation_time = read_u32(f);
        b->modification_time = read_u32(f);
        b->timescale = read_u32(f);
        b->duration = read_u32(f);
    } else {
        b->creation_time = read_u64(f);
        b->modification_time = read_u64(f);
        b->timescale = read_u32(f);
        b->duration = read_u64(f);
    }
    b->lan = read_u16(f);
    b->pre_defined = read_u16(f);
    return b->size;
}

int read_VisualSampleEntry(FILE *f, struct VisualSampleEntry *e) {
    read_box(f, &e->entry);
    FFREAD(e->entry.reserved, 1, 6, f);
    e->entry.data_reference_index = read_u16(f);
    e->pre_defined = read_u16(f);
    e->reserved = read_u16(f);
    FFREAD(e->pre_defined1, 4, 3, f);
    e->width = read_u16(f);
    e->height = read_u16(f);
    e->horizresolution = read_u32(f);
    e->vertresolution = read_u32(f);
    e->reserved1 = read_u32(f);
    e->frame_count = read_u16(f);
    FFREAD(e->compressorname, 1, 32, f);
    e->depth = read_u16(f);
    e->pre_defined2 = read_u16(f);
    if (e->pre_defined2 != -1) {
        VDBG(basemedia, "sample entry pre_defined %d, spec says -1", e->pre_defined2);
    }
    // probe_box(f, void *d)

    return 0;
}

extern int read_HEVCSampleEntry(FILE *f, struct SampleEntry **e);

int read_stsd_box(FILE *f, struct stsd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 's', 'd'));
    b->entry_count = read_u32(f);
    /* entries[] is a fixed table; a still image track has one entry, so a
     * count beyond the table is a damaged box, not something to honour */
    if (b->entry_count > sizeof(b->entries) / sizeof(b->entries[0])) {
        VERR(basemedia, "stsd: %u sample entries, at most %zu supported",
             b->entry_count, sizeof(b->entries) / sizeof(b->entries[0]));
        b->entry_count = 0;
        return b->size;
    }
    for (uint32_t i = 0; i < b->entry_count; i++) {
        struct box p;
        if (!probe_box(f, &p)) {
            b->entry_count = i;
            break;
        }
        struct SampleEntry *e = NULL;
        if (p.type == FOURCC2UINT('h', 'v', 'c', '1') ||
            p.type == FOURCC2UINT('h', 'e', 'v', '1')) {
            read_HEVCSampleEntry(f, &e);
        } else if (p.type == FOURCC2UINT('a', 'v', '0', '1')) {
            extern int read_AV1SampleEntry(FILE *f, struct SampleEntry **b);
            read_AV1SampleEntry(f, &e);
        } else {
            fseek(f, p.size, SEEK_CUR);
        }
        b->entries[i] = e;
    }
    return b->size;
}


/* 8.7.8 Chunk Offset Box (64-bit offsets) — co64.  Mutually exclusive
 * with stco; whichever appears second in the file overwrites stco. */
int read_co64_box(FILE *f, struct stco_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('c', 'o', '6', '4'));
    b->entry_count = fit_count(f, "co64", read_u32(f), 8);
    free(b->chunk_offset);
    b->chunk_offset = calloc(b->entry_count, sizeof(uint64_t));
    for (uint32_t i = 0; i < b->entry_count; i++) {
        uint32_t hi = read_u32(f);
        uint32_t lo = read_u32(f);
        b->chunk_offset[i] = ((uint64_t)hi << 32) | lo;
    }
    return b->size;
}

int read_stdp_box(FILE *f, struct stdp_box *b, int sample_count)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 'd', 'p'));
    sample_count = (int)fit_count(f, "stdp", sample_count > 0 ? (uint64_t)sample_count : 0, 2);
    b->priority = calloc(sample_count, 2);
    for (int i = 0; i < sample_count; i++) {
        b->priority[i] = read_u16(f);
    }
    return b->size;
}

int read_stts_box(FILE *f, struct stts_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 't', 's'));
    b->entry_count = fit_count(f, "stts", read_u32(f), 8);
    VDBG(basemedia, "%s size %" PRIu64 ", entry_count %d", type2name(b->type), b->size,
           b->entry_count);
    if (b->entry_count) {
        b->sample_count = calloc(b->entry_count, 4);
        b->sample_delta = calloc(b->entry_count, 4);
        for (uint32_t i = 0; i < b->entry_count; i++) {
            b->sample_count[i] = read_u32(f);
            b->sample_delta[i] = read_u32(f);
        }
    }
    return b->size;
}

int read_ctts_box(FILE *f, struct ctts_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('c', 't', 't', 's'));
    b->entry_count = fit_count(f, "ctts", read_u32(f), 8);
    b->sample_count = calloc(b->entry_count, 4);
    b->sample_offset = calloc(b->entry_count, 4);
    for (uint32_t i = 0; i < b->entry_count; i++) {
        b->sample_count[i] = read_u32(f);
        b->sample_offset[i] = read_u32(f);
    }
    return b->size;
}

int read_stsc_box(FILE *f, struct stsc_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 's', 'c'));
    b->entry_count = fit_count(f, "stsc", read_u32(f), 12);
    VDBG(basemedia, "%s size %" PRIu64 ", entry_count %d", type2name(b->type), b->size,
           b->entry_count);

    b->first_chunk = calloc(b->entry_count, 4);
    b->sample_per_chunk = calloc(b->entry_count, 4);
    b->sample_description_index = calloc(b->entry_count, 4);
    for (uint32_t i = 0; i < b->entry_count; i++) {
        b->first_chunk[i] = read_u32(f);
        b->sample_per_chunk[i] = read_u32(f);
        b->sample_description_index[i] = read_u32(f);
        VDBG(basemedia, "first chunk %d, sample per chunk %d, sample description index %d", b->first_chunk[i], b->sample_per_chunk[i], b->sample_description_index[i]);
    }
    return b->size;
}

int read_stco_box(FILE *f, struct stco_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 'c', 'o'));
    b->entry_count = fit_count(f, "stco", read_u32(f), 4);
    VDBG(basemedia, "%s size %" PRIu64 ", entry_count %d", type2name(b->type), b->size,
           b->entry_count);

    b->chunk_offset = calloc(b->entry_count, sizeof(uint64_t));
    for (uint32_t i = 0; i < b->entry_count; i++) {
        b->chunk_offset[i] = (uint64_t)read_u32(f);
    }
    return b->size;
}

int read_stsz_box(FILE *f, struct stsz_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 's', 'z'));
    b->sample_size = read_u32(f);
    b->sample_count = fit_count(f, "stsz", read_u32(f), b->sample_size ? 1 : 4);
    VDBG(basemedia, "%s size %" PRIu64 ", sample_size %d, sample_count %d",
           type2name(b->type), b->size, b->sample_size, b->sample_count);

    free(b->entry_size);
    b->entry_size = calloc(b->sample_count, 4);
    if (!b->entry_size) {
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < b->sample_count; i++) {
        b->entry_size[i] = (b->sample_size == 0) ? read_u32(f) : b->sample_size;
        VDBG(basemedia, "entry size %d", b->entry_size[i]);
    }

    return b->size;
}

int read_stss_box(FILE *f, struct stss_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 't', 's', 's'));
    b->entry_count = fit_count(f, "stss", read_u32(f), 4);
    b->sample_number = calloc(b->entry_count, 4);
    for (uint32_t i = 0; i < b->entry_count; i++) {
        b->sample_number[i] = read_u32(f);
    }
    return b->size;
}


int read_sgpd_box(FILE *f, struct sgpd_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 'g', 'p', 'd'));
    FFREAD(&b->grouping_type, 4, 1, f);
    // b->grouping_type = SWAP(b->grouping_type);
    if (b->version == 1) {
        b->default_length = read_u32(f);
    } else if (b->version >= 2) {
        b->default_sample_description_index = read_u32(f);
    }
    VDBG(basemedia, "SGPD: version %d, name %s, default_length %d", b->version,
           type2name(b->grouping_type), b->default_length);

    b->entry_count = fit_count(f, "sgpd", read_u32(f), 1);
    VDBG(basemedia, "size %" PRIu64 ", name %s, count %d", b->size,
           type2name(b->grouping_type), b->entry_count);
    b->description_length = calloc(b->entry_count, 4);
    // b->entries = calloc(b->entry_count, sizeof(struct SampleGroupEntry));
    for (uint32_t i = 0; i < b->entry_count; i++) {
        if (b->version == 1) {
            if (b->default_length == 0) {
                b->description_length[i] = read_u32(f);
            } else {
                b->description_length[i] = b->default_length;
            }
        }
        // SampleGroupEntry
        // read_SampleGroupEntry(f, b->entries + i, b->description_length[i]);
    }
    return b->size;
}

int read_sbgp_box(FILE *f, struct sbgp_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('s', 'b', 'g', 'p'));
    b->grouping_type = read_u32(f);
    if (b->version == 1) {
        b->grouping_type_parameter = read_u32(f);
    }
    b->entry_count = fit_count(f, "sbgp", read_u32(f), 8);
    VDBG(basemedia, "size %" PRIu64 ", name %s, count %d", b->size,
           type2name(b->grouping_type), b->entry_count);
    if (b->entry_count) {
        b->sample_count = calloc(b->entry_count, 4);
        b->group_description_index = calloc(b->entry_count, 4);
        for (uint32_t i = 0; i < b->entry_count; i++) {
            b->sample_count[i] = read_u32(f);
            b->group_description_index[i] = read_u32(f);
        }
    }
    return b->size;
}

int read_stbl_box(FILE *f, struct stbl_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('s', 't', 'b', 'l'));
    long stsd_pos = ftell(f);
    read_stsd_box(f, &b->stsd);
    /* continue after the stsd box as declared, however much of it the
     * sample entry readers consumed (or refused to) */
    if (b->stsd.size >= 8) {
        fseek(f, stsd_pos + (long)b->stsd.size, SEEK_SET);
    }
    int64_t s = b->size - 8 - b->stsd.size;
    while (s > 0) {
        struct box p;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "STBL: %s left %"PRIu64"", type2name(type), s);
        if (p.size < 8 || (int64_t)p.size > s) break;
        switch (type) {
        case FOURCC2UINT('s', 't', 'd', 'p'):
            read_stdp_box(f, &b->stdp, b->stsz.sample_count);
            break;
        case FOURCC2UINT('s', 't', 't', 's'):
            read_stts_box(f, &b->stts);
            break;
        case FOURCC2UINT('s', 't', 's', 'c'):
            read_stsc_box(f, &b->stsc);
            break;
        case FOURCC2UINT('s', 't', 'c', 'o'):
            read_stco_box(f, &b->stco);
            break;
        case FOURCC2UINT('c', 'o', '6', '4'):
            read_co64_box(f, &b->stco);
            break;
        case FOURCC2UINT('c', 't', 't', 's'):
            read_ctts_box(f, &b->ctts);
            break;
        case FOURCC2UINT('s', 't', 's', 'z'):
        case FOURCC2UINT('s', 't', 'z', '2'):
            read_stsz_box(f, &b->stsz);
            break;
        case FOURCC2UINT('s', 't', 's', 's'):
            read_stss_box(f, &b->stss);
            break;
        case FOURCC2UINT('s', 'g', 'p', 'd'):
            read_sgpd_box(f, &b->sgpd);
            break;
        case FOURCC2UINT('s', 'b', 'g', 'p'):
            read_sbgp_box(f, &b->sbgp);
            break;
        default:
            fseek(f, p.size, SEEK_CUR);
            break;
        }
        s -= (p.size);
    }
    return b->size;
}

int read_minf_box(FILE *f, struct minf_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('m', 'i', 'n', 'f'));
    int64_t s = b->size - 8;
    while (s > 0) {
        struct box p;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "MINF: %s left %"PRIu64"", type2name(type), s);
        if (p.size < 8 || (int64_t)p.size > s) break;
        switch (type) {
        case FOURCC2UINT('v', 'm', 'h', 'd'):
            read_vmhd_box(f, &b->vmhd);
            break;
        case FOURCC2UINT('s', 'm', 'h', 'd'):
        case FOURCC2UINT('h', 'm', 'h', 'd'):
        case FOURCC2UINT('s', 't', 'h', 'd'):
        case FOURCC2UINT('n', 'm', 'h', 'd'):
            fseek(f, p.size, SEEK_CUR);
            break;
        case FOURCC2UINT('d', 'i', 'n', 'f'):
            read_dinf_box(f, &b->dinf);
            break;
        case FOURCC2UINT('s', 't', 'b', 'l'):
            read_stbl_box(f, &b->stbl);
            break;
        default:
            fseek(f, p.size, SEEK_CUR);
            break;
        }
        s -= (p.size);
    }
    return b->size;
}

int read_elng_box(FILE *f, struct elng_box *b)
{
    FFREAD_BOX_FULL(b, f, FOURCC2UINT('e', 'l', 'n', 'g'));
    read_till_null(f, &b->extended_language);
    return b->size;
}

int read_mdia_box(FILE *f, struct mdia_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('m', 'd', 'i', 'a'));
    read_mdhd_box(f, &b->mdhd);
    read_hdlr_box(f, &b->hdlr);
    struct box p;
    uint32_t type = probe_box(f, &p);
    if (type == FOURCC2UINT('e', 'l', 'n', 'g')) {
        read_elng_box(f, &b->elng);
    }
    read_minf_box(f, &b->minf);
    /* mdhd + hdlr + minf should fill the box exactly; a file where they do
     * not is damaged or carries boxes we skip, neither a reason to abort */
    if (b->size - b->minf.size - b->mdhd.size - b->hdlr.size != 8) {
        VDBG(basemedia, "MDIA: %" PRIu64 " bytes not covered by mdhd/hdlr/minf",
             b->size - b->minf.size - b->mdhd.size - b->hdlr.size - 8);
    }
    return b->size;
}

int read_idat_box(FILE *f, struct idat_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('i', 'd', 'a', 't'));
    b->data = malloc(b->size - 8);
    FFREAD(b->data, 1, b->size - 8, f);
    return b->size;
}

int
read_grpl_box(FILE *f, struct grpl_box *b)
{
    FFREAD_BOX_ST(b, f, FOURCC2UINT('g', 'r', 'p', 'l'));
    int s = b->size - 8;
    int n = 0;
    while (s) {
        struct EntityToGroupBox *p = malloc(sizeof(struct EntityToGroupBox));
        read_full_box(f, p);
        p->group_id = read_u32(f);
        p->num_entities_in_group = read_u32(f);
        VDBG(basemedia, "group_id %d, type %s, num_entities_in_group %d",
               p->group_id, type2name(p->type), p->num_entities_in_group);
        p->entity_id = calloc(p->num_entities_in_group, 4);
        for (uint32_t i = 0; i < p->num_entities_in_group; i++) {
            p->entity_id[i] = read_u32(f);
        }
        b->entities[n++] = p;
        s -= p->size;
    }
    b->num_entity = n;
    return b->size;
}

void free_grpl_box(struct grpl_box *b)
{
    for (int i = 0; i < b->num_entity; i++) {
        free(b->entities[i]->entity_id);
        free(b->entities[i]);
    }
}

int
read_meta_box(FILE *f, struct meta_box *meta)
{
    FFREAD_BOX_FULL(meta, f, FOURCC2UINT('m', 'e', 't', 'a'));
    int64_t size = meta->size - 12;
    while (size > 0) {
        struct box b;
        uint32_t type = probe_box(f, &b);
        VDBG(basemedia, "META: %s, size %" PRIu64 "", UINT2TYPE(type), b.size);
        if (b.size < 8 || (int64_t)b.size > size) break;
        switch (type) {
        case FOURCC2UINT('h', 'd', 'l', 'r'):
            read_hdlr_box(f, &meta->hdlr);
            break;
        case FOURCC2UINT('p', 'i', 't', 'm'):
            read_pitm_box(f, &meta->pitm);
            break;
        case FOURCC2UINT('i', 'l', 'o', 'c'):
            read_iloc_box(f, &meta->iloc);
            break;
        case FOURCC2UINT('i', 'i', 'n', 'f'):
            read_iinf_box(f, &meta->iinf);
            break;
        case FOURCC2UINT('i', 'p', 'r', 'p'):
            read_iprp_box(f, &meta->iprp);
            break;
        case FOURCC2UINT('i', 'r', 'e', 'f'):
            read_iref_box(f, &meta->iref);
            break;
        case FOURCC2UINT('d', 'i', 'n', 'f'):
            read_dinf_box(f, &meta->dinf);
            break;
        case FOURCC2UINT('i', 'd', 'a', 't'):
            read_idat_box(f, &meta->idat);
            break;
        case FOURCC2UINT('g', 'r', 'p', 'l'):
            read_grpl_box(f, &meta->grpl);
            break;
        case FOURCC2UINT('i', 'p', 'r', 'o'):
            read_ipro_box(f, &meta->ipro);
            break;
        default:
            fseek(f, b.size, SEEK_CUR);
            break;
        }
        size -= b.size;
        VDBG(basemedia, "META: %s, read %" PRIu64 ", left %"PRIu64"", UINT2TYPE(type), b.size, size);
    }
    return meta->size;
}

int read_trak_box(FILE *f, struct trak_box *b)
{
    memset(b, 0, sizeof(*b));
    FFREAD_BOX_ST(b, f, FOURCC2UINT('t', 'r', 'a', 'k'));
    read_tkhd_box(f, &b->tkhd);
    int64_t s = b->size - 8 - b->tkhd.size;
    while (s > 0) {
        struct box p;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "TRAK: %s, left %"PRIu64"", type2name(type), s);
        if (p.size < 8 || (int64_t)p.size > s) break;
        switch (type) {
            case FOURCC2UINT('t', 'r', 'e', 'f'):
            case FOURCC2UINT('t', 'r', 'g', 'r'):
            case FOURCC2UINT('e', 'd', 't', 's'):
            case FOURCC2UINT('m', 'e', 't', 'a'):
                fseek(f, p.size, SEEK_CUR);
                break;
            case FOURCC2UINT('m', 'd', 'i', 'a'):
                read_mdia_box(f, &b->mdia);
                break;
            default:
                fseek(f, p.size, SEEK_CUR);
                break;
        }
        s -= (p.size);
    }
    return b->size;
}

int
read_moov_box(FILE *f, struct moov_box *b)
{
    memset(b, 0, sizeof(*b));
    FFREAD_BOX_ST(b, f, FOURCC2UINT('m', 'o', 'o', 'v'));
    read_mvhd_box(f, &b->mvhd);

    int64_t s = b->size - b->mvhd.size - 8;
    int loop_guard = 0;
    while (s > 0 && loop_guard < 1000) {
        loop_guard++;
        struct box p;
        uint32_t type = probe_box(f, &p);
        VDBG(basemedia, "MOOV: %s left %"PRIu64"", type2name(type), s);
        switch (type) {
            case FOURCC2UINT('t', 'r', 'a', 'k'):
                b->trak_num ++;
                if (b->trak_num == 1) {
                    b->trak = calloc(1, sizeof(struct trak_box));
                } else {
                    b->trak = realloc(b->trak, sizeof(struct trak_box) * b->trak_num);
                }
                read_trak_box(f, b->trak + b->trak_num - 1);
                break;
            default:
                fseek(f, p.size, SEEK_CUR);
                break;
        }
        s -= (p.size);
    }
    return b->size;
}

void free_hdlr_box(struct hdlr_box *b)
{
    if (b->name) {
        free(b->name);
    }
}

void free_dref_box(struct dref_box *b)
{
    if (b->entry_count) {
        for (uint32_t i = 0; i < b->entry_count; i++) {
            struct DataEntryBox *e = b->entries + i;
            free(e->name);
            free(e->location);
        }
        free(b->entries);
    }
}

void free_dinf_box(struct dinf_box *b)
{
    free_dref_box(&b->dref);
}

void free_iloc_box(struct iloc_box *b)
{
    if (b->item_count) {
        for (int i = 0; i < b->item_count; i++) {
            free(b->items[i].extents);
        }
        free(b->items);
    }
}


void free_iinf_box(struct iinf_box *b)
{
    /* the table is allocated for the count the box declared, which a
     * damaged box may have cut down to zero since */
    for (uint32_t i = 0; b->item_infos && i < b->entry_count; i++) {
        free(b->item_infos[i].item_name);
        free(b->item_infos[i].content_type);
        free(b->item_infos[i].content_encoding);
    }
    free(b->item_infos);
    b->item_infos = NULL;
}

void free_idat_box(struct idat_box *b)
{
    if (b->data) {
        free(b->data);
    }
}

void free_iref_box(struct iref_box *b)
{
    if (b->refs_count) {
        for (int i = 0; i < b->refs_count; i++) {
            free(b->refs[i].to_item_ids);
        }
        free(b->refs);
    }
}

void free_pixi_box(struct pixi_box *b) {
    if (b->num_channels)
        free(b->bits_per_channel);
}

void free_auxc_box(struct auxC_box *b) {
    if (b->aux_type)
        free(b->aux_type);
    if (b->aux_subtype)
        free(b->aux_subtype);
}

extern void free_hvcc_box(struct box *b);

void free_ipco_box(struct ipco_box *b)
{
    for (int i = 0; i < b->n_property; i ++) {
        if (b->property[i]) {
            if (b->property[i]->type == FOURCC2UINT('h', 'v', 'c', 'C')) {
                free_hvcc_box(b->property[i]);
            } else if (b->property[i]->type == FOURCC2UINT('p', 'i', 'x', 'i')) {
                free_pixi_box((struct pixi_box *)b->property[i]);
            } else if(b->property[i]->type == FOURCC2UINT('a', 'u', 'x', 'C')) {
                free_auxc_box((struct auxC_box *)b->property[i]);
            } else if (b->property[i]->type == FOURCC2UINT('c', 'o', 'l', 'r')) {
                free(((struct colr_box *)b->property[i])->icc_data);
            } else if (b->property[i]->type == FOURCC2UINT('a', 'v', '1', 'C')) {
                free_av1c_box(b->property[i]);
            }
            free(b->property[i]);
        }
    }
}

void free_ipma_box(struct ipma_box *b)
{
    for (uint32_t i = 0; i < b->entry_count; i++) {
        if (b->entries[i].association_count) {
            free(b->entries[i].property_index);
        }
    }
    free(b->entries);
}


void free_iprp_box(struct iprp_box *b)
{
    free_ipco_box(&b->ipco);
    free_ipma_box(&b->ipma);
    free_pixi_box(&b->pixi);
}

void free_meta_box(struct meta_box *b)
{
    free_hdlr_box(&b->hdlr);
    free_dinf_box(&b->dinf);
    free_iloc_box(&b->iloc);
    free_iinf_box(&b->iinf);
    free_iprp_box(&b->iprp);
    free_idat_box(&b->idat);
    free_iref_box(&b->iref);
    free_grpl_box(&b->grpl);
}

void free_elng_box(struct elng_box *b)
{
    if (b->extended_language) {
        free(b->extended_language);
    }
}

void free_stsd_box(struct stsd_box *b)
{
    extern void free_AV1SampleEntry(struct SampleEntry *e);
    extern void free_HEVCSampleEntry(struct SampleEntry *e);
    for (uint32_t i = 0; i < b->entry_count; i++) {
        struct SampleEntry *e = b->entries[i];
        if (!e)
            continue;
        if (e->type == FOURCC2UINT('a', 'v', '0', '1')) {
            free_AV1SampleEntry(e);
        } else if (e->type == FOURCC2UINT('h', 'v', 'c', '1') ||
                   e->type == FOURCC2UINT('h', 'e', 'v', '1')) {
            free_HEVCSampleEntry(e);
        }
        free(e);
    }
}

void free_stts_box(struct stts_box *b)
{
    if (b->entry_count) {
        free(b->sample_count);
        free(b->sample_delta);
    }
}

void free_ctts_box(struct ctts_box *b) {
    if (b->entry_count) {
        free(b->sample_count);
        free(b->sample_offset);
    }
}

void free_stsc_box(struct stsc_box *b) {
    if (b->entry_count) {
        free(b->first_chunk);
        free(b->sample_per_chunk);
        free(b->sample_description_index);
    }
}

void free_stco_box(struct stco_box *b)
{
    if (b->entry_count) {
        free(b->chunk_offset);
    }
}
void free_stss_box(struct stss_box *b) {
    if (b->entry_count) {
        free(b->sample_number);
    }
}

void free_stdp_box(struct stdp_box *b)
{
    if (b->priority) {
        free(b->priority);
    }
}

void free_sbgp_box(struct sbgp_box* b)
{
    if (b->entry_count) {
        free(b->group_description_index);
        free(b->sample_count);
    }
}

void free_sgpd_box(struct sgpd_box *b)
{
    if (b->entry_count) {
        free(b->description_length);
        // free(b->entries);
    }
}

void free_stbl_box(struct stbl_box *b) {
    free_stsd_box(&b->stsd);
    free_stts_box(&b->stts);
    free_stsc_box(&b->stsc);
    free_stco_box(&b->stco);
    free_stss_box(&b->stss);
    free_ctts_box(&b->ctts);
    free_stdp_box(&b->stdp);
    free_sbgp_box(&b->sbgp);
    free_sgpd_box(&b->sgpd);
    free(b->stsz.entry_size);
    b->stsz.entry_size = NULL;
}

void free_minf_box(struct minf_box *b)
{
    free_dinf_box(&b->dinf);
    free_stbl_box(&b->stbl);
}

void free_mdia_box(struct mdia_box *b)
{
    free_hdlr_box(&b->hdlr);
    free_elng_box(&b->elng);
    free_minf_box(&b->minf);
}

void free_tref_box(struct tref_box *b)
{
    if (b->ref_type.track_ids)
        free(b->ref_type.track_ids);
}

void free_trak_box(struct trak_box *b)
{
    free_mdia_box(&b->mdia);
    free_tref_box(&b->tref);
}

void free_moov_box(struct moov_box *b)
{
    for (int i = 0; i < b->trak_num; i++) {
        free_trak_box(&b->trak[i]);
    }
    free(b->trak);
    if (b->meta) {
        free_meta_box(b->meta);
        free(b->meta);
    }
    if (b->udta) {
        free(b->udta);
    }
}

/* Transformative properties (irot, imir, clap) act on the reconstructed
 * picture in the order they are associated in ipma.  The alpha plane has
 * already been merged into the packed samples, so it follows every
 * transform. */
int
packed_frame_transform(struct packed_frame *im, int kind, int nw, int nh,
                       int ox, int oy)
{
    uint8_t *dst = malloc((size_t)nw * nh * im->bpp);

    if (!dst) {
        return -1;
    }
    for (int y = 0; y < nh; y++) {
        uint8_t *drow = dst + (size_t)y * nw * im->bpp;
        for (int x = 0; x < nw; x++) {
            int sx, sy;

            switch (kind) {
            case PACKED_ROT90:
                sx = im->width - 1 - y;
                sy = x;
                break;
            case PACKED_ROT180:
                sx = im->width - 1 - x;
                sy = im->height - 1 - y;
                break;
            case PACKED_ROT270:
                sx = y;
                sy = im->height - 1 - x;
                break;
            case PACKED_VFLIP:
                sx = x;
                sy = im->height - 1 - y;
                break;
            case PACKED_HFLIP:
                sx = im->width - 1 - x;
                sy = y;
                break;
            default: /* PACKED_CROP */
                sx = x + ox;
                sy = y + oy;
                break;
            }
            memcpy(drow + (size_t)x * im->bpp,
                   im->pixels + (size_t)sy * im->pitch +
                       (size_t)sx * im->bpp, im->bpp);
        }
    }
    free(im->pixels);
    im->pixels = dst;
    im->width = nw;
    im->height = nh;
    im->pitch = nw * im->bpp;
    return 0;
}

/* Decode the tkhd 3x3 display matrix.  Only the 2x2 rotation/mirror part is
 * used; the translation column is a presentation offset, not a pixel
 * transform. */
int
tkhd_matrix_transforms(const struct tkhd_box *t, int kinds[2])
{
    int32_t m[9];
    int a, b, c, d, sa, sb, sc, sd;

    for (int i = 0; i < 9; i++)
        m[i] = (int32_t)SWAP(t->matrix[i]);
    a = m[0]; b = m[1]; c = m[3]; d = m[4];
#define SIGN16(v) ((v) > 32768 ? 1 : (v) < -32768 ? -1 : 0)
    sa = SIGN16(a); sb = SIGN16(b); sc = SIGN16(c); sd = SIGN16(d);
#undef SIGN16

    if (sa == 1 && sb == 0 && sc == 0 && sd == 1)
        return 0;
    if (sa == -1 && sb == 0 && sc == 0 && sd == -1) {
        kinds[0] = PACKED_ROT180;
        return 1;
    }
    if (sa == 0 && sb == 1 && sc == -1 && sd == 0) {
        kinds[0] = PACKED_ROT270;
        return 1;
    }
    if (sa == 0 && sb == -1 && sc == 1 && sd == 0) {
        kinds[0] = PACKED_ROT90;
        return 1;
    }
    if (sa == -1 && sb == 0 && sc == 0 && sd == 1) {
        kinds[0] = PACKED_HFLIP;
        return 1;
    }
    if (sa == 1 && sb == 0 && sc == 0 && sd == -1) {
        kinds[0] = PACKED_VFLIP;
        return 1;
    }
    if (sa == 0 && sb == 1 && sc == 1 && sd == 0) {
        kinds[0] = PACKED_ROT270;
        kinds[1] = PACKED_HFLIP;
        return 2;
    }
    if (sa == 0 && sb == -1 && sc == -1 && sd == 0) {
        kinds[0] = PACKED_ROT270;
        kinds[1] = PACKED_VFLIP;
        return 2;
    }
    return 0;                     /* unrecognised matrix: leave as-is */
}

/* The clean aperture is centred on the image centre displaced by the
 * offsets, both given as fractions. */
int
packed_clap_rect(const struct clap_box *c, int w, int h,
                 int *ox, int *oy, int *cw, int *ch)
{
    int64_t cwn = c->cleanApertureWidthN, cwd = c->cleanApertureWidthD;
    int64_t chn = c->cleanApertureHeightN, chd = c->cleanApertureHeightD;
    int64_t xn, xd, yn, yd, cwid, chgt;

    if (cwd <= 0 || chd <= 0 || c->horizOffD <= 0 || c->vertOffD <= 0 ||
        cwn < 0 || chn < 0 || cwn % cwd || chn % chd) {
        return -1;
    }
    cwid = cwn / cwd;
    chgt = chn / chd;
    if (cwid <= 0 || chgt <= 0) {
        return -1;
    }
    xn = ((int64_t)w - cwid) * c->horizOffD + 2 * (int64_t)c->horizOffN;
    xd = 2 * (int64_t)c->horizOffD;
    yn = ((int64_t)h - chgt) * c->vertOffD + 2 * (int64_t)c->vertOffN;
    yd = 2 * (int64_t)c->vertOffD;
    if (xn % xd || yn % yd) {
        return -1;
    }
    xn /= xd;
    yn /= yd;
    if (xn < 0 || yn < 0 || xn + cwid > w || yn + chgt > h) {
        return -1;
    }
    *ox = (int)xn;
    *oy = (int)yn;
    *cw = (int)cwid;
    *ch = (int)chgt;
    return 0;
}

int
packed_apply_transforms(const struct iprp_box *iprp, uint32_t item_id,
                        struct packed_frame *im)
{
    const struct ipma_box *ipma = &iprp->ipma;

    for (uint32_t i = 0; i < ipma->entry_count; i++) {
        if (ipma->entries[i].item_id != item_id) {
            continue;
        }
        for (int j = 0; j < ipma->entries[i].association_count; j++) {
            int idx = ipma->entries[i].property_index[j] & 0x7fff;
            struct box *prop;
            int nw, nh, ox = 0, oy = 0, kind;

            if (idx < 1 || idx > iprp->ipco.n_property) {
                continue;
            }
            prop = iprp->ipco.property[idx - 1];
            if (!prop) {
                continue;
            }
            if (prop->type == TYPE2UINT("irot")) {
                int angle = ((struct irot_box *)prop)->angle & 0x3;

                if (angle == 0) {
                    continue;
                }
                kind = angle == 1 ? PACKED_ROT90
                     : angle == 2 ? PACKED_ROT180 : PACKED_ROT270;
                nw = angle == 2 ? im->width : im->height;
                nh = angle == 2 ? im->height : im->width;
            } else if (prop->type == TYPE2UINT("imir")) {
                kind = ((struct imir_box *)prop)->axis ? PACKED_HFLIP
                                                       : PACKED_VFLIP;
                nw = im->width;
                nh = im->height;
            } else if (prop->type == TYPE2UINT("clap")) {
                if (packed_clap_rect((struct clap_box *)prop, im->width,
                                     im->height, &ox, &oy, &nw, &nh)) {
                    VWARN(basemedia, "ignoring a clean aperture that does "
                          "not fit the picture");
                    continue;
                }
                kind = PACKED_CROP;
            } else {
                /* pasp and the descriptive properties do not move pixels */
                continue;
            }
            if (packed_frame_transform(im, kind, nw, nh, ox, oy)) {
                return -1;
            }
        }
    }
    return 0;
}

static uint32_t
media_rd32(const uint8_t *p, int le)
{
    return le ? rd_le32(p) : rd_be32(p);
}

static uint16_t
media_rd16(const uint8_t *p, int le)
{
    return le ? rd_le16(p) : rd_be16(p);
}

/* The Exif item is a 4 byte TIFF header offset followed by the TIFF stream.
 * Only the Orientation tag of IFD0 is read; 0 means absent or unparsable. */
int
media_exif_orientation(const uint8_t *data, size_t len)
{
    const uint8_t *t;
    size_t tlen;
    uint32_t off, ifd;
    int le;

    if (!data || len < 8) {
        return 0;
    }
    off = (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
          (uint32_t)data[2] << 8 | data[3];
    if (off > len - 4) {
        return 0;
    }
    t = data + 4 + off;
    tlen = len - 4 - off;
    if (tlen < 8 || !((t[0] == 'I' && t[1] == 'I') ||
                      (t[0] == 'M' && t[1] == 'M'))) {
        return 0;
    }
    le = t[0] == 'I';
    if (media_rd16(t + 2, le) != 42) {
        return 0;
    }
    ifd = media_rd32(t + 4, le);
    if (ifd > tlen - 2) {
        return 0;
    }
    const uint8_t *p = t + ifd;
    uint16_t n = media_rd16(p, le);
    p += 2;
    for (int i = 0; i < n; i++, p += 12) {
        if (p + 12 > t + tlen) {
            return 0;
        }
        if (media_rd16(p, le) == 0x0112 && media_rd16(p + 2, le) == 3 &&
            media_rd32(p + 4, le) >= 1) {
            return media_rd16(p + 8, le);
        }
    }
    return 0;
}
