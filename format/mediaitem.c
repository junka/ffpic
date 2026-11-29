#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "byteorder.h"
#include "colorspace.h"
#include "mediaitem.h"
#include "vlog.h"

VLOG_REGISTER(mediaitem, INFO)

/* -------------------------------------------------------------------------
 * Container
 * ---------------------------------------------------------------------- */

static void
media_build_items(struct media_image *m)
{
    if (m->items || m->meta.iloc.item_count == 0) {
        return;
    }
    m->items = calloc(m->meta.iloc.item_count, sizeof(struct media_item));
    if (!m->items) {
        return;
    }
    m->item_num = m->meta.iloc.item_count;
    for (int i = 0; i < m->item_num; i++) {
        m->items[i].item = &m->meta.iloc.items[i];
        for (uint32_t j = 0; j < m->meta.iinf.entry_count; j++) {
            if (m->meta.iinf.item_infos[j].item_id ==
                m->items[i].item->item_id) {
                m->items[i].type = m->meta.iinf.item_infos[j].item_type;
            }
        }
    }
}

int
media_image_parse(struct media_image *m, FILE *f, uint64_t size)
{
    if (size < 12) {
        return -EINVAL;
    }
    fseek(f, 0, SEEK_SET);
    int ftyp_size = read_ftyp(f, &m->ftyp);
    if (ftyp_size < 0 || (uint64_t)ftyp_size > size) {
        return -EINVAL;
    }

    uint64_t left = size - ftyp_size;
    while (left >= 8) {
        struct box b;
        uint32_t type = probe_box(f, &b);
        /* probe_box zeroes the size of a box that is shorter than its own
         * header or runs past EOF; subtracting 0 would never end the loop */
        if (b.size < 8 || b.size > left) {
            VERR(mediaitem, "box %s size %" PRIu64 " runs past the file",
                 UINT2TYPE(type), b.size);
            break;
        }
        switch (type) {
        case FOURCC2UINT('m', 'e', 't', 'a'):
            read_meta_box(f, &m->meta);
            break;
        case FOURCC2UINT('m', 'o', 'o', 'v'): {
            struct moov_box *mv = realloc(m->moov, (m->moov_num + 1) *
                                                       sizeof(*mv));
            if (!mv) {
                return -ENOMEM;
            }
            m->moov = mv;
            memset(m->moov + m->moov_num, 0, sizeof(*mv));
            read_moov_box(f, m->moov + m->moov_num);
            m->moov_num++;
            break;
        }
        default:
            /* mdat is reached through iloc and the sample tables */
            fseek(f, b.size, SEEK_CUR);
            break;
        }
        left -= b.size;
        VDBG(mediaitem, "%s, read %" PRIu64 ", left %" PRIu64,
             UINT2TYPE(type), b.size, left);
    }
    media_build_items(m);
    return 0;
}

void
media_image_release(struct media_image *m)
{
    if (m->items) {
        for (int i = 0; i < m->item_num; i++) {
            free(m->items[i].data);
        }
        free(m->items);
        m->items = NULL;
    }
    for (int i = 0; i < m->moov_num; i++) {
        free_moov_box(m->moov + i);
    }
    free(m->moov);
    m->moov = NULL;
    m->moov_num = 0;
    free(m->ftyp.compatible_brands);
    m->ftyp.compatible_brands = NULL;
    free_meta_box(&m->meta);
}

int
media_image_has_primary(const struct media_image *m)
{
    return m->meta.pitm.type == FOURCC2UINT('p', 'i', 't', 'm');
}

uint32_t
media_image_primary_id(const struct media_image *m)
{
    return m->meta.pitm.item_id;
}

int
media_image_has_brand(const struct media_image *m, uint32_t brand)
{
    /* read_ftyp() stores the box type in major_brand and the file's major
     * brand in minor_version; compatible_brands[0] is the file minor
     * version, the actual brands start at index 1. */
    if (m->ftyp.minor_version == brand) {
        return 1;
    }
    if (!m->ftyp.compatible_brands) {
        return 0;
    }
    int n = (int)((m->ftyp.size - 12) / 4);
    for (int i = 1; i < n; i++) {
        if (m->ftyp.compatible_brands[i] == brand) {
            return 1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Item lookups
 * ---------------------------------------------------------------------- */

int
media_item_index(const struct media_image *m, uint32_t id)
{
    if (!m->items) {
        return -1;
    }
    for (int i = 0; i < m->item_num; i++) {
        if (m->items[i].item->item_id == id) {
            return i;
        }
    }
    return -1;
}

struct media_item *
media_item_find(const struct media_image *m, uint32_t id)
{
    int idx = media_item_index(m, id);

    return idx < 0 ? NULL : &m->items[idx];
}

const struct infe_box *
media_item_info(const struct media_image *m, uint32_t id)
{
    for (uint32_t i = 0; i < m->meta.iinf.entry_count; i++) {
        if (m->meta.iinf.item_infos[i].item_id == id) {
            return &m->meta.iinf.item_infos[i];
        }
    }
    return NULL;
}

int
media_item_protected(const struct media_image *m, uint32_t id)
{
    const struct infe_box *infe = media_item_info(m, id);

    return infe && infe->item_protection_index != 0;
}

uint64_t
media_item_size(const struct media_image *m, uint32_t id)
{
    int idx = media_item_index(m, id);
    uint64_t total = 0;

    if (idx < 0) {
        return 0;
    }
    for (int i = 0; i < m->items[idx].item->extent_count; i++) {
        total += m->items[idx].item->extents[i].extent_length;
    }
    return total;
}

/* XMP is a mime item whose content type is the RDF/XML one; other mime
 * items describe the picture differently. */
int
media_item_is_xmp(const struct media_image *m, uint32_t id)
{
    const struct infe_box *infe = media_item_info(m, id);

    return infe && infe->content_type &&
           strncmp(infe->content_type, "application/rdf+xml", 19) == 0;
}

struct box *
media_item_property(const struct media_image *m, uint32_t id,
                    uint32_t fourcc)
{
    const struct ipma_box *ipma = &m->meta.iprp.ipma;
    const struct ipco_box *ipco = &m->meta.iprp.ipco;

    for (uint32_t i = 0; i < ipma->entry_count; i++) {
        if (ipma->entries[i].item_id != id) {
            continue;
        }
        for (int j = 0; j < ipma->entries[i].association_count; j++) {
            int idx = ipma->entries[i].property_index[j] & 0x7fff;
            struct box *prop;

            if (idx < 1 || idx > ipco->n_property) {
                continue;
            }
            prop = ipco->property[idx - 1];
            if (prop && prop->type == fourcc) {
                return prop;
            }
        }
    }
    return NULL;
}

const struct colr_box *
media_item_colr(const struct media_image *m, uint32_t id)
{
    const struct ipma_box *ipma = &m->meta.iprp.ipma;
    const struct ipco_box *ipco = &m->meta.iprp.ipco;
    const struct colr_box *nclx = NULL;

    for (uint32_t i = 0; i < ipma->entry_count; i++) {
        if (ipma->entries[i].item_id != id) {
            continue;
        }
        for (int j = 0; j < ipma->entries[i].association_count; j++) {
            int idx = ipma->entries[i].property_index[j] & 0x7fff;
            const struct colr_box *colr;

            if (idx < 1 || idx > ipco->n_property || !ipco->property[idx - 1] ||
                ipco->property[idx - 1]->type != TYPE2UINT("colr")) {
                continue;
            }
            colr = (const struct colr_box *)ipco->property[idx - 1];
            if (colr->color_type == FOURCC2UINT('p', 'r', 'o', 'f') ||
                colr->color_type == FOURCC2UINT('r', 'I', 'C', 'C')) {
                return colr;
            }
            if (!nclx) {
                nclx = colr;
            }
        }
    }
    return nclx;
}

int
media_ref_targets(const struct itemtype_ref_box *r, uint32_t id)
{
    for (int i = 0; i < r->ref_count; i++) {
        if (r->to_item_ids[i] == id) {
            return 1;
        }
    }
    return 0;
}

int
media_item_has_ref(const struct media_image *m, uint32_t id, uint32_t type)
{
    for (int i = 0; i < m->meta.iref.refs_count; i++) {
        if (m->meta.iref.refs[i].type == type &&
            m->meta.iref.refs[i].from_item_id == id) {
            return 1;
        }
    }
    return 0;
}

int
media_item_dimg_target(const struct media_image *m, uint32_t id,
                       uint32_t *target)
{
    for (int i = 0; i < m->meta.iref.refs_count; i++) {
        const struct itemtype_ref_box *r = &m->meta.iref.refs[i];

        if (r->type != TYPE2UINT("dimg") || r->from_item_id != id) {
            continue;
        }
        if (r->ref_count == 0) {
            return -1;
        }
        *target = r->to_item_ids[0];
        return 0;
    }
    return -1;
}

/* Auxiliary types from ISO/IEC 23008-12 and the CICP systems URNs: auxid 1
 * carries alpha, auxid 2 carries depth. */
int
media_aux_is_alpha(const char *aux_type)
{
    return strcmp(aux_type, "urn:mpeg:hevc:2015:auxid:1") == 0 ||
           strcmp(aux_type, "urn:mpeg:avc:2015:auxid:1") == 0 ||
           strcmp(aux_type, "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha") == 0;
}

int
media_aux_is_depth(const char *aux_type)
{
    return strcmp(aux_type, "urn:mpeg:hevc:2015:auxid:2") == 0 ||
           strcmp(aux_type, "urn:mpeg:avc:2015:auxid:2") == 0 ||
           strcmp(aux_type, "urn:mpeg:mpegB:cicp:systems:auxiliary:depth") == 0;
}

int
media_find_alpha_item(const struct media_image *m, uint32_t color_id,
                      uint32_t coded_type)
{
    for (int i = 0; i < m->meta.iref.refs_count; i++) {
        const struct itemtype_ref_box *r = &m->meta.iref.refs[i];
        const struct auxC_box *auxc;
        int idx;

        if (r->type != TYPE2UINT("auxl") || !media_ref_targets(r, color_id)) {
            continue;
        }
        idx = media_item_index(m, r->from_item_id);
        if (idx < 0 || m->items[idx].type != coded_type) {
            continue;
        }
        auxc = (const struct auxC_box *)media_item_property(
            m, r->from_item_id, TYPE2UINT("auxC"));
        if (auxc && auxc->aux_type && !media_aux_is_alpha(auxc->aux_type)) {
            VDBG(mediaitem, "skipping auxl item %u: %s", r->from_item_id,
                 media_aux_is_depth(auxc->aux_type) ? "depth plane"
                                                    : auxc->aux_type);
            continue;
        }
        return idx;
    }
    return -1;
}

int
media_alpha_premultiplied(const struct media_image *m, uint32_t color_id,
                          uint32_t alpha_id)
{
    for (int i = 0; i < m->meta.iref.refs_count; i++) {
        const struct itemtype_ref_box *r = &m->meta.iref.refs[i];

        if (r->type == TYPE2UINT("prem") && r->from_item_id == color_id &&
            media_ref_targets(r, alpha_id)) {
            return 1;
        }
    }
    return media_item_property(m, color_id, TYPE2UINT("prem")) != NULL;
}

/* -------------------------------------------------------------------------
 * Payloads
 * ---------------------------------------------------------------------- */

void
media_item_drop(struct media_image *m, int idx)
{
    free(m->items[idx].data);
    m->items[idx].data = NULL;
    m->items[idx].length = 0;
}

/* Extents are stored back to back in the file (method 0) or in the meta idat
 * box (method 1); method 2 addresses other items, which cannot be resolved
 * into a byte range. */
int
media_item_read(struct media_image *m, FILE *f, int idx, uint64_t file_size)
{
    const struct item_location *loc = m->items[idx].item;
    uint64_t idat_len = m->meta.idat.data && m->meta.idat.size >= 8
                            ? m->meta.idat.size - 8 : 0;
    uint64_t total = 0, off = 0;
    uint8_t *buf;

    media_item_drop(m, idx);
    if (loc->extent_count == 0) {
        return 0;
    }
    if (loc->construct_method > 1) {
        VWARN(mediaitem, "item %u uses construction method %u, not supported",
              loc->item_id, (unsigned)loc->construct_method);
        return -ENOTSUP;
    }
    uint64_t limit = loc->construct_method == 0 ? file_size : idat_len;
    for (int i = 0; i < loc->extent_count; i++) {
        uint64_t at = loc->base_offset + loc->extents[i].extent_offset;
        uint64_t len = loc->extents[i].extent_length;

        if (at < loc->base_offset || at > limit || len > limit - at) {
            VERR(mediaitem, "item %u extent %d runs past the %s",
                 loc->item_id, i, loc->construct_method ? "idat box" : "file");
            return -EINVAL;
        }
        if (total + len < total || total + len > SIZE_MAX) {
            return -EOVERFLOW;
        }
        total += len;
    }

    buf = malloc(total ? (size_t)total : 1);
    if (!buf) {
        VERR(mediaitem, "cannot allocate %" PRIu64 " bytes for item %u",
             total, loc->item_id);
        return -ENOMEM;
    }
    for (int i = 0; i < loc->extent_count; i++) {
        uint64_t at = loc->base_offset + loc->extents[i].extent_offset;
        size_t len = (size_t)loc->extents[i].extent_length;

        if (len == 0) {
            continue;
        }
        if (loc->construct_method == 1) {
            memcpy(buf + off, m->meta.idat.data + at, len);
        } else if (fseek(f, (long)at, SEEK_SET) != 0 ||
                   fread(buf + off, 1, len, f) != len) {
            VERR(mediaitem, "cannot read item %u extent %d", loc->item_id, i);
            free(buf);
            return -EBADF;
        }
        off += len;
    }
    m->items[idx].data = buf;
    m->items[idx].length = off;
    VDBG(mediaitem, "read item %u, length %" PRIu64 ", method %u, extents %d",
         loc->item_id, off, (unsigned)loc->construct_method, loc->extent_count);
    return 0;
}

/* Exif and XMP describe the primary item through cdsc; a thumbnail points
 * at it through thmb. */
void
media_image_collect_metadata(struct media_image *m, uint32_t primary,
                             FILE *f, uint64_t file_size)
{
    if (!m->items) {
        return;
    }
    for (int i = 0; i < m->meta.iref.refs_count; i++) {
        const struct itemtype_ref_box *r = &m->meta.iref.refs[i];
        int idx;
        uint32_t type;

        if ((r->type != TYPE2UINT("cdsc") && r->type != TYPE2UINT("thmb")) ||
            !primary || !media_ref_targets(r, primary)) {
            continue;
        }
        idx = media_item_index(m, r->from_item_id);
        if (idx < 0) {
            continue;
        }
        type = m->items[idx].type;
        if (r->type == TYPE2UINT("thmb")) {
            if (!m->thumb_id) {
                m->thumb_id = r->from_item_id;
            }
        } else if (type == TYPE2UINT("Exif")) {
            if (!m->exif_id) {
                m->exif_id = r->from_item_id;
            }
        } else if (type == TYPE2UINT("mime")) {
            if (!m->xmp_id && media_item_is_xmp(m, r->from_item_id)) {
                m->xmp_id = r->from_item_id;
            }
        }
    }
    /* tolerate writers that omit the cdsc reference */
    for (int i = 0; i < m->item_num && !m->exif_id; i++) {
        if (m->items[i].type == TYPE2UINT("Exif")) {
            m->exif_id = m->items[i].item->item_id;
        }
    }
    for (int i = 0; i < m->item_num && !m->xmp_id; i++) {
        uint32_t id = m->items[i].item->item_id;

        if (m->items[i].type == TYPE2UINT("mime") && media_item_is_xmp(m, id)) {
            m->xmp_id = id;
        }
    }
    if (m->exif_id) {
        int idx = media_item_index(m, m->exif_id);

        if (idx >= 0 && media_item_read(m, f, idx, file_size) == 0) {
            m->exif_orientation =
                media_exif_orientation(m->items[idx].data,
                                       m->items[idx].length);
            media_item_drop(m, idx);
        }
    }
}

/* -------------------------------------------------------------------------
 * Info
 * ---------------------------------------------------------------------- */

static void
media_print_property(FILE *f, const struct box *b,
                     void (*prop)(FILE *out, const struct box *b))
{
    print_box(f, (void *)b);
    if (b->type == TYPE2UINT("ispe")) {
        const struct ispe_box *ispe = (const struct ispe_box *)b;
        fprintf(f, ", width %d, height %d", ispe->image_width,
                ispe->image_height);
    } else if (b->type == TYPE2UINT("pixi")) {
        const struct pixi_box *pixi = (const struct pixi_box *)b;
        fprintf(f, ", num_channels %d", pixi->num_channels);
        for (int i = 0; i < pixi->num_channels; i++) {
            fprintf(f, "%s%d", i ? "," : ", bits ", pixi->bits_per_channel[i]);
        }
    } else if (b->type == TYPE2UINT("irot")) {
        fprintf(f, ", angle %d", ((const struct irot_box *)b)->angle * 90);
    } else if (b->type == TYPE2UINT("imir")) {
        fprintf(f, ", axis %d", ((const struct imir_box *)b)->axis);
    } else if (b->type == TYPE2UINT("clap")) {
        const struct clap_box *clap = (const struct clap_box *)b;
        fprintf(f, ", width %d/%d, height %d/%d, offset %d/%d %d/%d",
                clap->cleanApertureWidthN, clap->cleanApertureWidthD,
                clap->cleanApertureHeightN, clap->cleanApertureHeightD,
                clap->horizOffN, clap->horizOffD, clap->vertOffN,
                clap->vertOffD);
    } else if (b->type == TYPE2UINT("pasp")) {
        const struct pasp_box *pasp = (const struct pasp_box *)b;
        fprintf(f, ", hSpacing %d, vSpacing %d", pasp->hSpacing,
                pasp->vSpacing);
    } else if (prop) {
        prop(f, b);
    }
}

static void
media_print_moov(FILE *f, const struct moov_box *m)
{
    fprintf(f, "\t");
    print_box(f, (void *)m);
    fprintf(f, "\n\ttrak num %d\n", m->trak_num);
    for (int i = 0; i < m->trak_num; i++) {
        const struct trak_box *t = &m->trak[i];
        const struct stbl_box *stbl = &t->mdia.minf.stbl;

        fprintf(f, "\t\t");
        print_box(f, (void *)t);
        fprintf(f, "\n\t\t");
        print_box(f, (void *)&t->mdia);
        fprintf(f, "\n\t\t\thandler type \"%s\": %s\n\t\t",
                type2name(t->mdia.hdlr.handler_type),
                t->mdia.hdlr.name ? t->mdia.hdlr.name : "");
        print_box(f, (void *)stbl);
        fprintf(f, "\n\t\tchunk count: %d\n", stbl->stco.entry_count);
        for (uint32_t j = 0; j < stbl->stco.entry_count; j++) {
            fprintf(f, "\t\toffset: 0x%lx\n",
                    (unsigned long)stbl->stco.chunk_offset[j]);
            /* stco counts chunks and stsz samples; they only line up one to
             * one in a well formed one-sample-per-chunk file */
            if (j < stbl->stsz.sample_count && stbl->stsz.entry_size) {
                fprintf(f, "\t\tsize: 0x%x\n", stbl->stsz.entry_size[j]);
            }
        }
    }
}

void
media_image_print(FILE *f, const char *name, const struct media_image *h,
                  int width, int height,
                  void (*prop)(FILE *out, const struct box *b))
{
    const struct iloc_box *iloc = &h->meta.iloc;
    int ext_ver = iloc->version == 1 || iloc->version == 2;

    fprintf(f, "%s file format:\n", name);
    fprintf(f, "-----------------------\n");
    fprintf(f, "\tbrand: %s", UINT2TYPE(h->ftyp.minor_version));
    /* frames decoded from a file without a primary item carry an empty
     * container, so the compatible brand list may be absent */
    if (h->ftyp.compatible_brands && ((int)h->ftyp.size - 12) / 4 >= 2) {
        fprintf(f, ", compatible %s", UINT2TYPE(h->ftyp.compatible_brands[1]));
    }
    fprintf(f, "\n");
    fprintf(f, "\theight: %d, width: %d\n", height, width);

    fprintf(f, "\tmeta box --------------\n\t");
    print_box(f, (void *)&h->meta.hdlr);
    fprintf(f, " pre_define=%d,handle_type=\"%s\"", h->meta.hdlr.pre_defined,
            UINT2TYPE(h->meta.hdlr.handler_type));
    if (h->meta.hdlr.name) {
        fprintf(f, ",name=%s", h->meta.hdlr.name);
    }
    fprintf(f, "\n\t");
    print_box(f, (void *)&h->meta.pitm);
    fprintf(f, " item_id=%u\n\t", h->meta.pitm.item_id);

    print_box(f, (void *)iloc);
    fprintf(f, "\n");
    for (int i = 0; i < iloc->item_count; i++) {
        const struct item_location *it = &iloc->items[i];

        fprintf(f, "\t\t");
        if (ext_ver) {
            fprintf(f, "construct_method=%d,", it->construct_method);
        }
        fprintf(f, "item_id=%u,data_ref_id=%d,base_offset=%" PRIu64
                ",extent_count=%d\n", it->item_id, it->data_ref_id,
                it->base_offset, it->extent_count);
        for (int j = 0; j < it->extent_count; j++) {
            fprintf(f, "\t\t\t");
            if (ext_ver) {
                fprintf(f, "extent_id=%" PRIu64 ",",
                        it->extents[j].extent_index);
            }
            fprintf(f, "extent_offset=%" PRIu64 ",extent_length=%" PRIu64 "\n",
                    it->extents[j].extent_offset, it->extents[j].extent_length);
        }
    }
    fprintf(f, "\n\t");

    print_box(f, (void *)&h->meta.iinf);
    fprintf(f, "\n");
    for (uint32_t i = 0; i < h->meta.iinf.entry_count; i++) {
        const struct infe_box *infe = &h->meta.iinf.item_infos[i];

        fprintf(f, "\t\t");
        print_box(f, (void *)infe);
        fprintf(f, " item_id=%u,item_protection_index=%d,item_type=%s\n",
                infe->item_id, infe->item_protection_index,
                UINT2TYPE(infe->item_type));
    }

    fprintf(f, "\t");
    print_box(f, (void *)&h->meta.iprp);
    fprintf(f, "\n\t\t");
    print_box(f, (void *)&h->meta.iprp.ipco);
    fprintf(f, "\n");
    for (int i = 0; i < h->meta.iprp.ipco.n_property; i++) {
        if (!h->meta.iprp.ipco.property[i]) {
            continue;
        }
        fprintf(f, "\t\t\t");
        media_print_property(f, h->meta.iprp.ipco.property[i], prop);
        fprintf(f, "\n");
    }
    fprintf(f, "\t\t");
    print_box(f, (void *)&h->meta.iprp.ipma);
    fprintf(f, "\n");
    for (uint32_t i = 0; i < h->meta.iprp.ipma.entry_count; i++) {
        const struct ipma_item *ipma = &h->meta.iprp.ipma.entries[i];

        fprintf(f, "\t\titem %u: association_count %d\n", ipma->item_id,
                ipma->association_count);
        for (int j = 0; j < ipma->association_count; j++) {
            fprintf(f, "\t\t\tessential %d, id %d\n",
                    ipma->property_index[j] >> 15,
                    ipma->property_index[j] & 0x7fff);
        }
    }
    fprintf(f, "\n\t");

    print_box(f, (void *)&h->meta.iref);
    fprintf(f, "\n");
    for (int i = 0; i < h->meta.iref.refs_count; i++) {
        const struct itemtype_ref_box *r = &h->meta.iref.refs[i];

        fprintf(f, "\t\tref_type=%s,from_item_id=%u,ref_count=%d",
                UINT2TYPE(r->type), r->from_item_id, r->ref_count);
        for (int j = 0; j < r->ref_count; j++) {
            fprintf(f, ",to_item=%u", r->to_item_ids[j]);
        }
        fprintf(f, "\n");
    }

    if (h->exif_id || h->xmp_id || h->thumb_id ||
        h->meta.ipro.protection_count) {
        fprintf(f, "\tmetadata:\n");
        if (h->exif_id) {
            fprintf(f, "\t\texif item %u, %" PRIu64 " bytes, orientation %d\n",
                    h->exif_id, media_item_size(h, h->exif_id),
                    h->exif_orientation);
        }
        if (h->xmp_id) {
            const struct infe_box *infe = media_item_info(h, h->xmp_id);
            fprintf(f, "\t\txmp item %u, %" PRIu64 " bytes, type %s\n",
                    h->xmp_id, media_item_size(h, h->xmp_id),
                    infe && infe->content_type ? infe->content_type : "?");
        }
        if (h->thumb_id) {
            fprintf(f, "\t\tthumbnail item %u, %" PRIu64 " bytes\n",
                    h->thumb_id, media_item_size(h, h->thumb_id));
        }
        if (h->meta.ipro.protection_count) {
            fprintf(f, "\t\tprotection entries %d\n",
                    h->meta.ipro.protection_count);
        }
        fprintf(f, "\n");
    }
    for (int i = 0; i < h->moov_num; i++) {
        media_print_moov(f, h->moov + i);
    }
}

/* -------------------------------------------------------------------------
 * Picture transforms
 * ---------------------------------------------------------------------- */

static struct packed_frame
media_frame_of(const struct pic *p)
{
    struct packed_frame f = {
        .pixels = p->pixels,
        .width = p->width,
        .height = p->height,
        .pitch = p->pitch,
        .bpp = p->depth >> 3,
    };
    return f;
}

static void
media_frame_store(const struct packed_frame *f, struct pic *p)
{
    p->pixels = f->pixels;
    p->width = f->width;
    p->height = f->height;
    p->pitch = f->pitch;
}

void
media_pic_apply_colr(const struct colr_box *colr, struct pic *p)
{
    struct cs_profile *cp = NULL;

    if (colr->icc_data && colr->icc_len) {
        cp = cs_profile_from_icc(colr->icc_data, colr->icc_len);
    }
    if (!cp && colr->color_type == FOURCC2UINT('n', 'c', 'l', 'x')) {
        cp = cs_profile_from_cicp(colr->color_primaries,
                                  colr->transfer_characteristics);
    }
    if (!cp) {
        return;
    }
    if (p->depth > 32) {
        cs_profile_apply_bgra16(cp, p->pixels, p->width, p->height, p->pitch);
    } else {
        cs_profile_apply_bgra(cp, p->pixels, p->width, p->height, p->pitch);
    }
    cs_profile_free(cp);
}

void
media_pic_apply_clap(const struct clap_box *c, struct pic *p)
{
    int ox, oy, cw, ch;

    if (packed_clap_rect(c, p->width, p->height, &ox, &oy, &cw, &ch) != 0) {
        return;
    }
    struct packed_frame f = media_frame_of(p);
    if (packed_frame_transform(&f, PACKED_CROP, cw, ch, ox, oy) < 0) {
        return;
    }
    media_frame_store(&f, p);
}

void
media_pic_apply_tkhd(const struct trak_box *trak, struct pic *p)
{
    int kinds[2];
    int n = tkhd_matrix_transforms(&trak->tkhd, kinds);

    if (n <= 0) {
        return;
    }
    struct packed_frame f = media_frame_of(p);
    for (int i = 0; i < n; i++) {
        int rot = kinds[i] == PACKED_ROT90 || kinds[i] == PACKED_ROT270;
        if (packed_frame_transform(&f, kinds[i], rot ? f.height : f.width,
                                   rot ? f.width : f.height, 0, 0) < 0) {
            break;
        }
    }
    media_frame_store(&f, p);
}

void
media_pic_apply_item_transforms(const struct media_image *m, uint32_t id,
                                struct pic *p)
{
    struct packed_frame f = media_frame_of(p);

    if (packed_apply_transforms(&m->meta.iprp, id, &f) < 0) {
        return;
    }
    media_frame_store(&f, p);
}

/* -------------------------------------------------------------------------
 * Overlay
 * ---------------------------------------------------------------------- */

/* u8 version, u8 flags, 4 x u16 fill, output size, 2 offsets per child.
 * The 16 bit values of an 8 bit output are left-aligned, so the high byte
 * carries the sample. */
int
media_iovl_parse(const struct media_item *it, uint16_t ref_count,
                 struct media_iovl *ov, size_t *offsets_at)
{
    const uint8_t *d = it->data;
    size_t len = (size_t)it->length;
    size_t pos;

    if (!d || len < 12 || d[0] != 0) {
        return -EINVAL;
    }
    ov->field_len = (d[1] & 1) ? 4 : 2;
    pos = 2;
    for (int i = 0; i < 4; i++) {
        ov->fill[i] = rd_be16(d + pos);
        pos += 2;
    }
    if (pos + (size_t)2 * ov->field_len +
            (size_t)ref_count * 2 * ov->field_len > len) {
        return -EINVAL;
    }
    if (ov->field_len == 2) {
        ov->width = rd_be16(d + pos);
        ov->height = rd_be16(d + pos + 2);
    } else {
        ov->width = rd_be32(d + pos);
        ov->height = rd_be32(d + pos + 4);
    }
    pos += (size_t)2 * ov->field_len;
    *offsets_at = pos;
    /* A sanity bound keeps the pitch arithmetic and the allocation inside
     * the range of int; real overlay canvases are far smaller. */
    return ov->width && ov->height && ov->width <= 65535 &&
           ov->height <= 65535 ? 0 : -EINVAL;
}

void
media_iovl_offset(const struct media_item *it, const struct media_iovl *ov,
                  size_t offsets_at, int i, int32_t *dx, int32_t *dy)
{
    const uint8_t *d = it->data + offsets_at + (size_t)i * 2 * ov->field_len;

    if (ov->field_len == 2) {
        *dx = (int16_t)rd_be16(d);
        *dy = (int16_t)rd_be16(d + 2);
    } else {
        *dx = (int32_t)rd_be32(d);
        *dy = (int32_t)rd_be32(d + 4);
    }
}

/* Source-over composite of one straight-alpha BGRA pixel. */
static void
media_blend8(uint8_t *dst, const uint8_t *src)
{
    unsigned sa = src[3], da = dst[3], da2, oa;

    if (sa == 0) {
        return;
    }
    if (sa == 255) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 255;
        return;
    }
    da2 = (da * (255 - sa) + 127) / 255;
    oa = sa + da2;
    for (int c = 0; c < 3; c++) {
        dst[c] = (uint8_t)((src[c] * sa + dst[c] * da2 + oa / 2) / oa);
    }
    dst[3] = (uint8_t)oa;
}

static void
media_blend16(uint16_t *dst, const uint16_t *src)
{
    uint32_t sa = src[3], da = dst[3];
    uint64_t da2, oa;

    if (sa == 0) {
        return;
    }
    if (sa == 65535) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 65535;
        return;
    }
    da2 = ((uint64_t)da * (65535 - sa) + 32767) / 65535;
    oa = sa + da2;
    for (int c = 0; c < 3; c++) {
        dst[c] = (uint16_t)(((uint64_t)src[c] * sa +
                             (uint64_t)dst[c] * da2 + oa / 2) / oa);
    }
    dst[3] = (uint16_t)oa;
}

void
media_canvas_fill(struct pic *canvas, const uint16_t fill[4])
{
    int wide = canvas->depth > 32;

    for (int y = 0; y < canvas->height; y++) {
        uint8_t *row = (uint8_t *)canvas->pixels + (size_t)y * canvas->pitch;
        for (int x = 0; x < canvas->width; x++) {
            if (wide) {
                uint16_t *px = (uint16_t *)row + (size_t)x * 4;

                px[0] = fill[2];
                px[1] = fill[1];
                px[2] = fill[0];
                px[3] = fill[3];
            } else {
                uint8_t *px = row + (size_t)x * 4;

                px[0] = (uint8_t)(fill[2] >> 8);
                px[1] = (uint8_t)(fill[1] >> 8);
                px[2] = (uint8_t)(fill[0] >> 8);
                px[3] = (uint8_t)(fill[3] >> 8);
            }
        }
    }
}

void
media_canvas_blit(struct pic *canvas, const struct pic *src, int dx, int dy)
{
    int wide = canvas->depth > 32;
    int bpp = wide ? 8 : 4;
    long long x0 = dx < 0 ? 0 : dx;
    long long y0 = dy < 0 ? 0 : dy;
    long long x1 = (long long)dx + src->width;
    long long y1 = (long long)dy + src->height;

    if (x1 > canvas->width) {
        x1 = canvas->width;
    }
    if (y1 > canvas->height) {
        y1 = canvas->height;
    }
    for (long long y = y0; y < y1; y++) {
        for (long long x = x0; x < x1; x++) {
            const uint8_t *sp = (const uint8_t *)src->pixels +
                                (size_t)(y - dy) * src->pitch +
                                (size_t)(x - dx) * bpp;
            uint8_t *dp = (uint8_t *)canvas->pixels +
                          (size_t)y * canvas->pitch + (size_t)x * bpp;

            if (wide) {
                media_blend16((uint16_t *)dp, (const uint16_t *)sp);
            } else {
                media_blend8(dp, sp);
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Track samples
 * ---------------------------------------------------------------------- */

static uint32_t
media_stsc_spc(const struct stsc_box *stsc, uint32_t ci)
{
    uint32_t one = ci + 1, r = 0;

    for (uint32_t i = 0; i < stsc->entry_count; i++) {
        if (stsc->first_chunk[i] <= one) {
            r = stsc->sample_per_chunk[i];
        }
    }
    return r;
}

/* Chunks are contiguous and stsc gives the run lengths. */
int
media_collect_samples(const struct stbl_box *stbl, uint32_t timescale,
                      struct media_sample_ref **out, int *count_out)
{
    int count = (int)stbl->stsz.sample_count;

    *out = NULL;
    *count_out = 0;
    if (count <= 0 || stbl->stco.entry_count == 0) {
        return -EINVAL;
    }
    struct media_sample_ref *tab = calloc((size_t)count, sizeof(*tab));
    if (!tab) {
        return -ENOMEM;
    }
    if (timescale == 0) {
        timescale = 1;
    }
    uint32_t ei = 0;
    uint32_t erem = stbl->stts.entry_count ? stbl->stts.sample_count[0] : 0;
    int si = 0;

    for (uint32_t ci = 0; ci < stbl->stco.entry_count && si < count; ci++) {
        uint64_t cum = stbl->stco.chunk_offset[ci];
        uint32_t spc = media_stsc_spc(&stbl->stsc, ci);

        if (spc == 0) {
            spc = (uint32_t)(count - si);
        }
        for (uint32_t k = 0; k < spc && si < count; k++, si++) {
            uint32_t dt = 0;
            tab[si].offset = cum;
            tab[si].size = stbl->stsz.entry_size[si];
            if (ei < stbl->stts.entry_count) {
                dt = stbl->stts.sample_delta[ei];
                if (erem > 0 && --erem == 0 &&
                    ei + 1 < stbl->stts.entry_count) {
                    ei++;
                    erem = stbl->stts.sample_count[ei];
                }
            }
            tab[si].duration_ms =
                (uint32_t)(((uint64_t)dt * 1000 + timescale / 2) / timescale);
            cum += tab[si].size;
        }
    }
    if (si != count) {
        free(tab);
        return -EINVAL;
    }
    *out = tab;
    *count_out = count;
    return 0;
}

uint8_t *
media_read_sample(FILE *f, const struct media_sample_ref *s)
{
    uint8_t *data = malloc(s->size ? s->size : 1);

    if (!data) {
        return NULL;
    }
    if (s->size > 0) {
        if (fseek(f, (long)s->offset, SEEK_SET) != 0 ||
            fread(data, 1, s->size, f) != s->size) {
            free(data);
            return NULL;
        }
    }
    return data;
}
