#ifndef _HEIF_WRITE_H_
#define _HEIF_WRITE_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* One HEVC coded still picture to store as the primary item of a HEIF file
 * (ISO/IEC 23008-12).  The stream is Annex B: start code prefixed NAL units
 * holding at least one VPS, SPS and PPS and the slices of one intra picture.
 * Parameter sets go to the hvcC property, every other NAL unit goes to the
 * item data with a 4 byte length prefix (ISO/IEC 14496-15 8.3). */
struct heif_still {
    const uint8_t *annexb;
    size_t annexb_len;

    /* Optional nclx colr property (ISO/IEC 23091-2 code points); without it
     * a reader falls back to the SPS VUI or its own defaults. */
    int has_nclx;
    uint16_t colour_primaries;
    uint16_t transfer_characteristics;
    uint16_t matrix_coefficients;
    int full_range;
};

/* The fields of the SPS a HEIF writer needs: hvcC repeats some of them and
 * ispe/pixi describe the picture after the conformance window crop. */
struct heif_sps_info {
    uint8_t ptl[12];            /* general profile_tier_level, as coded */
    int max_sub_layers;         /* sps_max_sub_layers_minus1 + 1 */
    int temporal_id_nesting;
    int chroma_format_idc;
    int bit_depth_luma;
    int bit_depth_chroma;
    int width;                  /* cropped */
    int height;
};

/* Parse what heif_still needs out of one SPS NAL unit (with its 2 byte
 * header, emulation prevention bytes still in).  0 or -EINVAL. */
int heif_parse_sps(const uint8_t *nal, size_t len, struct heif_sps_info *info);

/* Write s as a complete HEIF file to f: ftyp, meta (hdlr, pitm, iinf, iloc,
 * iprp with hvcC, ispe, pixi and the optional colr) and mdat.  0 on success
 * or a negative errno. */
int heif_write_still(FILE *f, const struct heif_still *s);

#ifdef __cplusplus
}
#endif

#endif /* _HEIF_WRITE_H_ */
