#ifndef _NIC_H_
#define _NIC_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stdint.h>
#include <stddef.h>

#include "nic_format.h"

/*
 * Neural image codec decoder, the C side of python/nic.
 *
 * Model (.bin, written by python/nic/export.py): arch 1, the mean-scale
 * hyperprior; arch 2 (the grouped checkerboard model) is not read by this
 * file yet.  Only the synthesis half runs here: h_s turns z_hat into the
 * mean and scale of y, g_s turns y_hat into pixels.  The integer CDF tables
 * come from the file; nothing here evaluates a density.
 *
 * Bitstream and model layouts are in nic_format.h.
 *
 * The model id is the first 8 bytes of SHA-256 over the .bin file.
 *
 * Arch 2 has two modes.  Without the integer block (no "intmeta" tensor) the
 * scale path runs in float and a stream decodes reliably only where that float
 * rounds like the encoder's, which is not portable.  With the integer block
 * (python/nic/intscale.py) h_s, cc, sc and the heads run as int8 convolutions
 * in nic_int.c, so the scales that pick the CDF tables are identical to
 * Python's and arch 2 streams are portable.
 */

#define NIC_ID_LEN      8
#define NIC_HEADER_LEN  NIC_STREAM_HEADER_LEN
#define NIC_MAX_DIM     16384
#define NIC_MAX_PIXELS  (1u << 26)

struct nic_model;

struct nic_info {
    uint32_t width, height;
    uint8_t version;
    uint8_t rate_idx;
    uint8_t model_id[NIC_ID_LEN];
    uint32_t z_len;
};

/* Parses and validates a .bin file; the buffer is not kept. */
int nic_model_load(const uint8_t *buf, size_t len, struct nic_model **out);
void nic_model_free(struct nic_model *m);
const uint8_t *nic_model_id(const struct nic_model *m);
int nic_model_channels(const struct nic_model *m, int *N, int *M);

/* NIC_ARCH_MEAN_SCALE (1) or NIC_ARCH_GROUPED (2).  A grouped model loads and
 * reports itself, but nic_decode() returns -ENOTSUP for it until the arch 2
 * synthesis paths are implemented. */
int nic_model_arch(const struct nic_model *m);

/* Header only: needs no model, for probing. */
int nic_parse_header(const uint8_t *buf, size_t len, struct nic_info *info);

/* Decodes a whole .nic buffer into a malloc'ed width * height * 3 RGB
 * picture.  -EINVAL for a damaged stream or one made for another model. */
int nic_decode(const struct nic_model *m, const uint8_t *buf, size_t len,
               struct nic_info *info, uint8_t **rgb);

#ifdef __cplusplus
}
#endif

#endif /*_NIC_H_*/
