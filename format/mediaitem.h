#ifndef _MEDIAITEM_H_
#define _MEDIAITEM_H_

/*
 * The image item layer shared by the ISOBMFF still image formats (HEIF,
 * AVIF): the item table built from iloc/iinf, payload reading, property and
 * reference lookups, Exif/XMP discovery, transformative properties, overlay
 * composition and track sample tables.  Only the coded payload differs
 * between the formats; everything here is codec agnostic.
 */

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdio.h>

#include "basemedia.h"
#include "file.h"

/* Derived images can reference each other; refuse reference cycles instead
 * of recursing forever. */
#define MEDIA_MAX_DERIVED_DEPTH 8

struct media_item {
    const struct item_location *item;   /* a reference into meta.iloc */
    uint32_t type;                      /* infe item_type */
    uint64_t length;
    uint8_t *data;                      /* payload, once read */
};

struct media_image {
    struct ftyp_box ftyp;
    struct meta_box meta;

    int moov_num;
    struct moov_box *moov;

    int item_num;
    struct media_item *items;

    /* metadata items tied to the primary picture */
    uint32_t exif_id;
    uint32_t xmp_id;
    uint32_t thumb_id;
    int exif_orientation;   /* Exif Orientation tag, 0 when absent */
};

/* Read the top level boxes (ftyp, meta, moov) of a file of size bytes and
 * build the item table.  Returns -EINVAL when there is no usable ftyp. */
int media_image_parse(struct media_image *m, FILE *f, uint64_t size);
void media_image_release(struct media_image *m);

int media_image_has_primary(const struct media_image *m);
uint32_t media_image_primary_id(const struct media_image *m);
/* The ftyp major brand or one of the compatible brands. */
int media_image_has_brand(const struct media_image *m, uint32_t brand);

/* Item lookups by item_id. */
int media_item_index(const struct media_image *m, uint32_t id);
struct media_item *media_item_find(const struct media_image *m, uint32_t id);
const struct infe_box *media_item_info(const struct media_image *m,
                                       uint32_t id);
/* An item carrying a protection index is encrypted. */
int media_item_protected(const struct media_image *m, uint32_t id);
/* Payload size from iloc, without reading it. */
uint64_t media_item_size(const struct media_image *m, uint32_t id);
int media_item_is_xmp(const struct media_image *m, uint32_t id);

/* The first property of type fourcc that ipma associates with the item. */
struct box *media_item_property(const struct media_image *m, uint32_t id,
                                uint32_t fourcc);
/* The colr property; an ICC profile wins over nclx when both are given. */
const struct colr_box *media_item_colr(const struct media_image *m,
                                       uint32_t id);

int media_ref_targets(const struct itemtype_ref_box *r, uint32_t id);
/* Does any reference of this type start at the item? */
int media_item_has_ref(const struct media_image *m, uint32_t id,
                       uint32_t type);
/* First target of the item's dimg reference. */
int media_item_dimg_target(const struct media_image *m, uint32_t id,
                           uint32_t *target);

/* Index of the alpha auxiliary item (an auxl reference to color_id, of
 * item type coded_type and an alpha auxC, or no auxC at all), or -1. */
int media_find_alpha_item(const struct media_image *m, uint32_t color_id,
                          uint32_t coded_type);
/* Premultiplied alpha: a prem reference from the colour to the alpha item,
 * or a prem property on the colour item. */
int media_alpha_premultiplied(const struct media_image *m, uint32_t color_id,
                              uint32_t alpha_id);
int media_aux_is_alpha(const char *aux_type);
int media_aux_is_depth(const char *aux_type);

/* Read the payload of items[idx] by joining its extents, from the file
 * (construction method 0) or the meta idat box (method 1).  Replaces any
 * payload read earlier; on failure the item holds no payload. */
int media_item_read(struct media_image *m, FILE *f, int idx,
                    uint64_t file_size);
void media_item_drop(struct media_image *m, int idx);

/* Find the Exif, XMP and thumbnail items of primary and read the Exif
 * orientation. */
void media_image_collect_metadata(struct media_image *m, uint32_t primary,
                                  FILE *f, uint64_t file_size);

/* Print the container; prop prints the codec configuration property boxes
 * that the generic printer does not know. */
void media_image_print(FILE *out, const char *name,
                       const struct media_image *m, int width, int height,
                       void (*prop)(FILE *out, const struct box *b));

/* Transforms of a decoded BGRA / 16 bit BGRA picture, in place. */
void media_pic_apply_colr(const struct colr_box *colr, struct pic *p);
void media_pic_apply_clap(const struct clap_box *c, struct pic *p);
void media_pic_apply_tkhd(const struct trak_box *trak, struct pic *p);
/* irot, imir and clap of the item in ipma order. */
void media_pic_apply_item_transforms(const struct media_image *m,
                                     uint32_t id, struct pic *p);

/* ISO/IEC 23008-12 overlay derived image ('iovl'). */
struct media_iovl {
    uint16_t fill[4];           /* R, G, B, A (straight alpha) */
    uint32_t width, height;
    int field_len;              /* 2 or 4 bytes per value */
};

int media_iovl_parse(const struct media_item *it, uint16_t ref_count,
                     struct media_iovl *ov, size_t *offsets_at);
/* Read the signed horizontal and vertical offset of child i. */
void media_iovl_offset(const struct media_item *it,
                       const struct media_iovl *ov, size_t offsets_at,
                       int i, int32_t *dx, int32_t *dy);
void media_canvas_fill(struct pic *canvas, const uint16_t fill[4]);
/* Source-over composite src at (dx,dy), clipped to the canvas. */
void media_canvas_blit(struct pic *canvas, const struct pic *src, int dx,
                       int dy);

/* Track samples. */
struct media_sample_ref {
    uint64_t offset;
    uint32_t size;
    uint32_t duration_ms;
};

/* Map every sample of a track to its file offset, size and duration. */
int media_collect_samples(const struct stbl_box *stbl, uint32_t timescale,
                          struct media_sample_ref **out, int *count_out);
uint8_t *media_read_sample(FILE *f, const struct media_sample_ref *s);

#ifdef __cplusplus
}
#endif

#endif /* _MEDIAITEM_H_ */
