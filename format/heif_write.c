/*
 * HEIF writer: wraps one HEVC coded still picture into a HEIF file.
 *
 * The layout is the smallest one every reader understands:
 *
 *   ftyp  heic (or heix) with mif1, heic/heix compatible
 *   meta  hdlr 'pict', pitm 1, iinf { infe hvc1 }, iloc v0,
 *         iprp { ipco { hvcC, ispe, pixi [, colr nclx] }, ipma }
 *   mdat  the item: length prefixed non parameter set NAL units
 *
 * See ISO/IEC 23008-12 (HEIF), ISO/IEC 14496-12 (ISOBMFF boxes) and
 * ISO/IEC 14496-15 8.3 (hvcC and the item sample format).
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bitstream.h"
#include "golomb.h"
#include "heif_write.h"
#include "vlog.h"

VLOG_REGISTER(heif_write, INFO)

enum {
    NAL_IRAP_FIRST = 16,        /* BLA_W_LP */
    NAL_IRAP_LAST = 23,         /* RSV_IRAP_VCL23 */
    NAL_VPS = 32,
    NAL_SPS = 33,
    NAL_PPS = 34,
    NAL_AUD = 35,
    NAL_PREFIX_SEI = 39,
    NAL_SUFFIX_SEI = 40,
};

/* ------------------------------------------------------------------ */
/* growable byte buffer with nested boxes                             */
/* ------------------------------------------------------------------ */

struct wbuf {
    uint8_t *data;
    size_t len, cap;
    int err;
};

static void
wb_put(struct wbuf *b, const void *p, size_t n)
{
    if (b->err) {
        return;
    }
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->len + n) {
            cap *= 2;
        }
        uint8_t *d = realloc(b->data, cap);
        if (!d) {
            b->err = -ENOMEM;
            return;
        }
        b->data = d;
        b->cap = cap;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void
wb_u8(struct wbuf *b, uint32_t v)
{
    uint8_t c = (uint8_t)v;
    wb_put(b, &c, 1);
}

static void
wb_u16(struct wbuf *b, uint32_t v)
{
    uint8_t c[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    wb_put(b, c, 2);
}

static void
wb_u32(struct wbuf *b, uint32_t v)
{
    uint8_t c[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8),
                    (uint8_t)v};
    wb_put(b, c, 4);
}

static void
wb_fourcc(struct wbuf *b, const char *t)
{
    wb_put(b, t, 4);
}

static void
wb_patch_u32(struct wbuf *b, size_t at, uint32_t v)
{
    if (b->err || at + 4 > b->len) {
        return;
    }
    b->data[at] = (uint8_t)(v >> 24);
    b->data[at + 1] = (uint8_t)(v >> 16);
    b->data[at + 2] = (uint8_t)(v >> 8);
    b->data[at + 3] = (uint8_t)v;
}

/* Opens a box; the returned offset goes to box_end, which fills its size. */
static size_t
box_begin(struct wbuf *b, const char *type)
{
    size_t at = b->len;
    wb_u32(b, 0);
    wb_fourcc(b, type);
    return at;
}

static size_t
fullbox_begin(struct wbuf *b, const char *type, int version, uint32_t flags)
{
    size_t at = box_begin(b, type);
    wb_u32(b, ((uint32_t)version << 24) | (flags & 0xFFFFFF));
    return at;
}

static void
box_end(struct wbuf *b, size_t at)
{
    if (b->len - at > UINT32_MAX) {
        b->err = -EFBIG;
        return;
    }
    wb_patch_u32(b, at, (uint32_t)(b->len - at));
}

/* ------------------------------------------------------------------ */
/* Annex B NAL units                                                  */
/* ------------------------------------------------------------------ */

struct nal {
    const uint8_t *p;
    size_t len;
    int type;
};

/* Splits an Annex B stream at its start codes.  Trailing zero bytes belong
 * to the next start code (trailing_zero_8bits), not to the NAL unit. */
static int
split_annexb(const uint8_t *d, size_t n, struct nal **out)
{
    size_t cap = 8, cnt = 0;
    struct nal *v = malloc(cap * sizeof(*v));
    if (!v) {
        return -ENOMEM;
    }
    size_t i = 0;
    /* find the first start code */
    while (i + 3 <= n && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) {
        i++;
    }
    while (i + 3 <= n) {
        size_t s = i + 3;
        size_t e = s;
        while (e + 3 <= n && !(d[e] == 0 && d[e + 1] == 0 && d[e + 2] == 1)) {
            e++;
        }
        if (e + 3 > n) {
            e = n;
        }
        size_t next = e;
        while (e > s && d[e - 1] == 0) {
            e--;
        }
        if (e - s >= 2) {
            if (cnt == cap) {
                cap *= 2;
                struct nal *nv = realloc(v, cap * sizeof(*v));
                if (!nv) {
                    free(v);
                    return -ENOMEM;
                }
                v = nv;
            }
            v[cnt].p = d + s;
            v[cnt].len = e - s;
            v[cnt].type = (d[s] >> 1) & 0x3F;
            cnt++;
        }
        i = next;
    }
    *out = v;
    return (int)cnt;
}

/* NAL payload without emulation prevention bytes (7.4.2). */
static uint8_t *
nal_to_rbsp(const uint8_t *p, size_t n, size_t *out_len)
{
    uint8_t *r = malloc(n ? n : 1);
    if (!r) {
        return NULL;
    }
    size_t k = 0;
    int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        r[k++] = p[i];
    }
    *out_len = k;
    return r;
}

/* ------------------------------------------------------------------ */
/* SPS                                                                */
/* ------------------------------------------------------------------ */

int
heif_parse_sps(const uint8_t *nal, size_t len, struct heif_sps_info *info)
{
    if (!nal || len < 2 + 13 || ((nal[0] >> 1) & 0x3F) != NAL_SPS) {
        return -EINVAL;
    }
    size_t rlen;
    uint8_t *rbsp = nal_to_rbsp(nal + 2, len - 2, &rlen);
    if (!rbsp) {
        return -ENOMEM;
    }
    if (rlen < 13 || rlen > INT32_MAX) {
        free(rbsp);
        return -EINVAL;
    }
    memset(info, 0, sizeof(*info));
    info->max_sub_layers = ((rbsp[0] >> 1) & 7) + 1;
    info->temporal_id_nesting = rbsp[0] & 1;
    /* general_profile_space .. general_level_idc: 96 bits, byte aligned */
    memcpy(info->ptl, rbsp + 1, 12);

    int rc = -EINVAL;
    struct bits_vec *v = bits_vec_alloc(rbsp, (int)rlen, BITS_MSB);
    if (!v) {
        free(rbsp);
        return -ENOMEM;
    }
    SKIP_BITS(v, 8 + 96);
    /* profile_tier_level(1, sps_max_sub_layers_minus1), 7.3.3 */
    int sub = info->max_sub_layers - 1;
    int prof_present[8] = {0}, level_present[8] = {0};
    for (int i = 0; i < sub; i++) {
        prof_present[i] = READ_BIT(v);
        level_present[i] = READ_BIT(v);
    }
    if (sub > 0) {
        SKIP_BITS(v, 2 * (8 - sub));
    }
    for (int i = 0; i < sub; i++) {
        if (prof_present[i]) {
            SKIP_BITS(v, 88);
        }
        if (level_present[i]) {
            SKIP_BITS(v, 8);
        }
    }
    uint32_t sps_id = GOL_UE(v);
    uint32_t chroma = GOL_UE(v);
    int separate = 0;
    if (chroma == 3) {
        separate = READ_BIT(v);
    }
    uint32_t w = GOL_UE(v);
    uint32_t h = GOL_UE(v);
    uint32_t crop[4] = {0, 0, 0, 0};
    if (READ_BIT(v)) {
        for (int i = 0; i < 4; i++) {
            crop[i] = GOL_UE(v);
        }
    }
    uint32_t bdl = GOL_UE(v);
    uint32_t bdc = GOL_UE(v);
    /* past the end the reader returns zeros, which the range checks below
     * refuse as exp-Golomb codes too long to be real */
    int overrun = bits_vec_left_bits(v) < 0;
    bits_vec_free(v);                   /* frees rbsp too */

    if (overrun || sps_id > 15 || chroma > 3 || w == 0 || h == 0 ||
        w > 65535 || h > 65535 || bdl > 8 || bdc > 8) {
        return rc;
    }
    /* SubWidthC / SubHeightC, table 6-1; separate planes code as 4:0:0 */
    int cat = separate ? 0 : (int)chroma;
    uint32_t sw = (cat == 1 || cat == 2) ? 2 : 1;
    uint32_t sh = cat == 1 ? 2 : 1;
    uint64_t cw = (uint64_t)sw * ((uint64_t)crop[0] + crop[1]);
    uint64_t ch = (uint64_t)sh * ((uint64_t)crop[2] + crop[3]);
    if (cw >= w || ch >= h) {
        return rc;
    }
    info->chroma_format_idc = (int)chroma;
    info->bit_depth_luma = (int)bdl + 8;
    info->bit_depth_chroma = (int)bdc + 8;
    info->width = (int)(w - cw);
    info->height = (int)(h - ch);
    return 0;
}

/* ------------------------------------------------------------------ */
/* boxes                                                              */
/* ------------------------------------------------------------------ */

/* HEVCDecoderConfigurationRecord, ISO/IEC 14496-15 8.3.3.1 */
static void
write_hvcc(struct wbuf *b, const struct heif_sps_info *sps,
           const struct nal *nals, int n)
{
    size_t at = box_begin(b, "hvcC");
    wb_u8(b, 1);                                /* configurationVersion */
    wb_put(b, sps->ptl, 12);
    wb_u16(b, 0xF000);                          /* min_spatial_segmentation_idc 0 */
    wb_u8(b, 0xFC);                             /* parallelismType 0: unknown */
    wb_u8(b, 0xFC | sps->chroma_format_idc);
    wb_u8(b, 0xF8 | (sps->bit_depth_luma - 8));
    wb_u8(b, 0xF8 | (sps->bit_depth_chroma - 8));
    wb_u16(b, 0);                               /* avgFrameRate */
    /* constantFrameRate 0, numTemporalLayers, temporalIdNested,
     * lengthSizeMinusOne 3 */
    wb_u8(b, ((sps->max_sub_layers & 7) << 3) |
                 (sps->temporal_id_nesting << 2) | 3);
    static const int types[3] = {NAL_VPS, NAL_SPS, NAL_PPS};
    wb_u8(b, 3);                                /* numOfArrays */
    for (int t = 0; t < 3; t++) {
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            cnt += nals[i].type == types[t];
        }
        wb_u8(b, 0x80 | types[t]);              /* array_completeness 1 */
        wb_u16(b, (uint32_t)cnt);
        for (int i = 0; i < n; i++) {
            if (nals[i].type == types[t]) {
                wb_u16(b, (uint32_t)nals[i].len);
                wb_put(b, nals[i].p, nals[i].len);
            }
        }
    }
    box_end(b, at);
}

static int
nal_goes_to_item(int type)
{
    /* VCL units and SEI; parameter sets live in hvcC, an access unit
     * delimiter or end of sequence/bitstream means nothing in an item */
    return type < NAL_VPS || type == NAL_PREFIX_SEI || type == NAL_SUFFIX_SEI;
}

/* 'heic' promises the Main or Main Still Picture profile (23008-12 B.4.1);
 * anything else (Main 10, range extensions, 4:0:0) is 'heix'. */
static const char *
pick_brand(const struct heif_sps_info *sps)
{
    int idc = sps->ptl[0] & 0x1F;
    uint32_t compat = ((uint32_t)sps->ptl[1] << 24) |
                      ((uint32_t)sps->ptl[2] << 16) |
                      ((uint32_t)sps->ptl[3] << 8) | sps->ptl[4];
    int main8 = idc == 1 || idc == 3 || (compat & (1u << 30)) ||
                (compat & (1u << 28));
    if (main8 && sps->chroma_format_idc == 1 && sps->bit_depth_luma == 8 &&
        sps->bit_depth_chroma == 8) {
        return "heic";
    }
    return "heix";
}

static int
build_file(struct wbuf *b, const struct heif_still *s, const struct nal *nals,
           int n, const struct heif_sps_info *sps)
{
    size_t item_len = 0;
    for (int i = 0; i < n; i++) {
        if (nal_goes_to_item(nals[i].type)) {
            item_len += 4 + nals[i].len;
        }
    }
    const char *brand = pick_brand(sps);

    size_t ftyp = box_begin(b, "ftyp");
    wb_fourcc(b, brand);
    wb_u32(b, 0);                               /* minor_version */
    wb_fourcc(b, "mif1");
    wb_fourcc(b, brand);
    box_end(b, ftyp);

    size_t meta = fullbox_begin(b, "meta", 0, 0);

    size_t hdlr = fullbox_begin(b, "hdlr", 0, 0);
    wb_u32(b, 0);                               /* pre_defined */
    wb_fourcc(b, "pict");
    wb_u32(b, 0);
    wb_u32(b, 0);
    wb_u32(b, 0);
    wb_u8(b, 0);                                /* empty name */
    box_end(b, hdlr);

    size_t pitm = fullbox_begin(b, "pitm", 0, 0);
    wb_u16(b, 1);
    box_end(b, pitm);

    size_t iinf = fullbox_begin(b, "iinf", 0, 0);
    wb_u16(b, 1);
    size_t infe = fullbox_begin(b, "infe", 2, 0);
    wb_u16(b, 1);                               /* item_ID */
    wb_u16(b, 0);                               /* item_protection_index */
    wb_fourcc(b, "hvc1");
    wb_u8(b, 0);                                /* empty item_name */
    box_end(b, infe);
    box_end(b, iinf);

    /* iloc v0: 4 byte offset and length, no base offset; the offset is
     * patched once the size of meta is known */
    size_t iloc = fullbox_begin(b, "iloc", 0, 0);
    wb_u8(b, 0x44);                             /* offset_size 4, length_size 4 */
    wb_u8(b, 0x00);                             /* base_offset_size 0, reserved */
    wb_u16(b, 1);                               /* item_count */
    wb_u16(b, 1);                               /* item_ID */
    wb_u16(b, 0);                               /* data_reference_index */
    wb_u16(b, 1);                               /* extent_count */
    size_t extent_offset_at = b->len;
    wb_u32(b, 0);
    wb_u32(b, (uint32_t)item_len);
    box_end(b, iloc);

    size_t iprp = box_begin(b, "iprp");
    size_t ipco = box_begin(b, "ipco");
    write_hvcc(b, sps, nals, n);
    size_t ispe = fullbox_begin(b, "ispe", 0, 0);
    wb_u32(b, (uint32_t)sps->width);
    wb_u32(b, (uint32_t)sps->height);
    box_end(b, ispe);
    size_t pixi = fullbox_begin(b, "pixi", 0, 0);
    if (sps->chroma_format_idc == 0) {
        wb_u8(b, 1);
        wb_u8(b, (uint32_t)sps->bit_depth_luma);
    } else {
        wb_u8(b, 3);
        wb_u8(b, (uint32_t)sps->bit_depth_luma);
        wb_u8(b, (uint32_t)sps->bit_depth_chroma);
        wb_u8(b, (uint32_t)sps->bit_depth_chroma);
    }
    box_end(b, pixi);
    int nprops = 3;
    if (s->has_nclx) {
        size_t colr = box_begin(b, "colr");
        wb_fourcc(b, "nclx");
        wb_u16(b, s->colour_primaries);
        wb_u16(b, s->transfer_characteristics);
        wb_u16(b, s->matrix_coefficients);
        wb_u8(b, s->full_range ? 0x80 : 0);
        box_end(b, colr);
        nprops++;
    }
    box_end(b, ipco);

    /* ipma v0 flags 0: 7 bit property indices; only the decoder
     * configuration is essential */
    size_t ipma = fullbox_begin(b, "ipma", 0, 0);
    wb_u32(b, 1);                               /* entry_count */
    wb_u16(b, 1);                               /* item_ID */
    wb_u8(b, (uint32_t)nprops);
    wb_u8(b, 0x80 | 1);                         /* hvcC */
    for (int i = 2; i <= nprops; i++) {
        wb_u8(b, (uint32_t)i);
    }
    box_end(b, ipma);
    box_end(b, iprp);
    box_end(b, meta);

    size_t mdat = box_begin(b, "mdat");
    size_t data_at = b->len;
    for (int i = 0; i < n; i++) {
        if (nal_goes_to_item(nals[i].type)) {
            wb_u32(b, (uint32_t)nals[i].len);
            wb_put(b, nals[i].p, nals[i].len);
        }
    }
    box_end(b, mdat);
    if (data_at > UINT32_MAX) {
        b->err = -EFBIG;
    }
    wb_patch_u32(b, extent_offset_at, (uint32_t)data_at);
    return b->err;
}

int
heif_write_still(FILE *f, const struct heif_still *s)
{
    if (!f || !s || !s->annexb || !s->annexb_len) {
        return -EINVAL;
    }
    struct nal *nals = NULL;
    int n = split_annexb(s->annexb, s->annexb_len, &nals);
    if (n < 0) {
        return n;
    }
    int counts[3] = {0, 0, 0};
    int vcl = 0, non_irap = 0, sps_at = -1;
    int rc = 0;
    for (int i = 0; i < n; i++) {
        int t = nals[i].type;
        if (t >= NAL_VPS && t <= NAL_PPS) {
            counts[t - NAL_VPS]++;
            if (nals[i].len > UINT16_MAX) {
                rc = -EINVAL;
            }
            if (t == NAL_SPS && sps_at < 0) {
                sps_at = i;
            }
        } else if (t < NAL_VPS) {
            vcl++;
            non_irap += t < NAL_IRAP_FIRST || t > NAL_IRAP_LAST;
        }
        if (nals[i].len > UINT32_MAX - 4) {
            rc = -EFBIG;
        }
    }
    /* an image item is one intra coded picture (23008-12 B.2.1) */
    if (!rc && (!counts[0] || !counts[1] || !counts[2] || !vcl || non_irap ||
                counts[0] > UINT16_MAX || counts[1] > UINT16_MAX ||
                counts[2] > UINT16_MAX)) {
        VERR(heif_write, "need VPS, SPS, PPS and IRAP slices (%d/%d/%d, %d "
             "slices, %d not IRAP)", counts[0], counts[1], counts[2], vcl,
             non_irap);
        rc = -EINVAL;
    }
    struct heif_sps_info sps;
    if (!rc) {
        rc = heif_parse_sps(nals[sps_at].p, nals[sps_at].len, &sps);
        if (rc) {
            VERR(heif_write, "unusable SPS");
        }
    }
    struct wbuf b = {0};
    if (!rc) {
        rc = build_file(&b, s, nals, n, &sps);
    }
    if (!rc && fwrite(b.data, 1, b.len, f) != b.len) {
        rc = -EIO;
    }
    free(b.data);
    free(nals);
    return rc;
}
