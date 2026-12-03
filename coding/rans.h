#ifndef _RANS_H_
#define _RANS_H_

#ifdef __cplusplus
extern "C"{
#endif

#include <stdint.h>
#include <stddef.h>

/*
 * rANS for the neural image codec, bit exact with python/nic/rans.py.
 *
 * 32-bit state, RANS_PRECISION-bit frequencies, byte-wise renormalisation.
 * The stream starts with the final encoder state as 4 big-endian bytes,
 * followed by the renormalisation bytes in decode order.
 *
 * A table is a CDF of n + 2 entries: cdf[0] = 0, cdf[n + 1] = RANS_TOTAL,
 * strictly increasing.  Symbols 0..n-1 are in-range values, symbol n is the
 * escape.  An out-of-range value v is coded as the escape followed by
 * u = (v < 0) ? -2v-1 : 2(v-n) as a nibble count minus one and that many
 * nibbles, low first, each a uniform RANS_BYPASS_BITS-bit symbol.
 */

#define RANS_PRECISION   16
#define RANS_TOTAL       (1u << RANS_PRECISION)
#define RANS_L           (1u << 23)
#define RANS_BYPASS_BITS 4

/* Symbol lookup tables index the top (RANS_PRECISION - RANS_LUT_SHIFT) bits of
 * the masked state, i.e. 4096 entries at shift 4. */
#define RANS_LUT_SHIFT   4
#define RANS_LUT_SIZE    (RANS_TOTAL >> RANS_LUT_SHIFT)

/* 0 if cdf[0..n+1] is a valid table for n in-range symbols, -EINVAL if not */
int rans_cdf_check(const uint32_t *cdf, int n);

struct rans_dec {
    uint32_t x;
    const uint8_t *buf;
    size_t len, pos;
};

int rans_dec_init(struct rans_dec *d, const uint8_t *buf, size_t len);

/* Decodes one value against a checked table into *val.  -EINVAL when the
 * stream is truncated or an escaped value does not fit an int32_t. */
int rans_dec_symbol(struct rans_dec *d, const uint32_t *cdf, int n, int32_t *val);

/* Same, with a symbol lookup table indexed by (x & RANS_MASK) >> shift.  The
 * compiler has to be told the shift, since it decides the table size; the
 * caller passes the one nic_load_tables built the LUT with. */
int rans_dec_symbol_lut(struct rans_dec *d, const uint32_t *cdf, const uint16_t *lut,
                        int n, int32_t *val);

struct rans_sym {
    uint32_t start, freq;
};

/* Symbols are queued in order and coded backwards by rans_enc_finish(). */
struct rans_enc {
    struct rans_sym *syms;
    size_t count, cap;
};

void rans_enc_init(struct rans_enc *e);
int rans_enc_symbol(struct rans_enc *e, const uint32_t *cdf, int n, int32_t val);

/* Hands back a malloc'ed stream in *out; the queue is emptied either way. */
int rans_enc_finish(struct rans_enc *e, uint8_t **out, size_t *len);
void rans_enc_free(struct rans_enc *e);

#ifdef __cplusplus
}
#endif

#endif /*_RANS_H_*/
