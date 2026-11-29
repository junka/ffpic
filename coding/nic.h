#ifndef _NIC_H_
#define _NIC_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stdint.h>
#include <stddef.h>

/*
 * Neural image codec decoder, the C side of python/nic.
 *
 * Model (.bin, written by python/nic/export.py): arch 1, the mean-scale
 * hyperprior.  Only the synthesis half runs here: h_s turns z_hat into the
 * mean and scale of y, g_s turns y_hat into pixels.  The integer CDF tables
 * come from the file; nothing here evaluates a density.
 *
 * Bitstream (.nic, written by python/nic/codec.py), big-endian:
 *   "NIC0" u8 version u8[8] model_id u32 width u32 height u8 rate_idx
 *   u32 z_len, z rANS stream, y rANS stream (rest of the buffer)
 *
 * The model id is the first 8 bytes of SHA-256 over the .bin file.
 *
 * h_s runs in floating point and the y tables are chosen by comparing its
 * scales, so a stream decodes reliably only where h_s rounds like the
 * encoder did.  An integer h_s is the next step.
 */

#define NIC_ID_LEN      8
#define NIC_HEADER_LEN  26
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
