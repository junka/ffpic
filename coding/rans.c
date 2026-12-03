#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "rans.h"

#define RANS_MASK        (RANS_TOTAL - 1)
#define RANS_BYPASS_FREQ (1u << (RANS_PRECISION - RANS_BYPASS_BITS))
/* nibbles that can carry a 64-bit escape payload */
#define RANS_MAX_NIBBLES (1 << RANS_BYPASS_BITS)

int
rans_cdf_check(const uint32_t *cdf, int n)
{
    if (!cdf || n < 0 || (uint32_t)n + 1 > RANS_TOTAL)
        return -EINVAL;
    if (cdf[0] != 0 || cdf[n + 1] != RANS_TOTAL)
        return -EINVAL;
    for (int i = 0; i <= n; i++) {
        if (cdf[i + 1] <= cdf[i])
            return -EINVAL;
    }
    return 0;
}

int
rans_dec_init(struct rans_dec *d, const uint8_t *buf, size_t len)
{
    if (!buf || len < 4)
        return -EINVAL;
    d->x = (uint32_t)buf[0] << 24 | (uint32_t)buf[1] << 16 |
           (uint32_t)buf[2] << 8 | buf[3];
    d->buf = buf;
    d->len = len;
    d->pos = 4;
    return 0;
}

static int
rans_dec_advance(struct rans_dec *d, uint32_t start, uint32_t freq)
{
    /* start <= (x & mask) < start + freq, so this stays below 2^32 */
    uint32_t x = freq * (d->x >> RANS_PRECISION) + (d->x & RANS_MASK) - start;

    while (x < RANS_L) {
        if (d->pos >= d->len)
            return -EINVAL;
        x = x << 8 | d->buf[d->pos++];
    }
    d->x = x;
    return 0;
}

static int
rans_dec_bypass(struct rans_dec *d, uint32_t *v)
{
    *v = (d->x & RANS_MASK) >> (RANS_PRECISION - RANS_BYPASS_BITS);
    return rans_dec_advance(d, *v * RANS_BYPASS_FREQ, RANS_BYPASS_FREQ);
}

/* largest s with cdf[s] <= target, over the n + 1 symbols */
static int
rans_find(const uint32_t *cdf, int n, uint32_t target)
{
    int lo = 0, hi = n + 1;

    while (hi - lo > 1) {
        int mid = lo + (hi - lo) / 2;
        if (cdf[mid] <= target)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

int
rans_dec_symbol(struct rans_dec *d, const uint32_t *cdf, int n, int32_t *val)
{
    uint32_t count, nib;
    uint64_t u = 0;
    int64_t v;
    int sym, ret;

    sym = rans_find(cdf, n, d->x & RANS_MASK);
    ret = rans_dec_advance(d, cdf[sym], cdf[sym + 1] - cdf[sym]);
    if (ret)
        return ret;
    if (sym < n) {
        *val = sym;
        return 0;
    }

    ret = rans_dec_bypass(d, &count);
    if (ret)
        return ret;
    count++;
    for (uint32_t i = 0; i < count; i++) {
        ret = rans_dec_bypass(d, &nib);
        if (ret)
            return ret;
        u |= (uint64_t)nib << (RANS_BYPASS_BITS * i);
    }
    if (u > (uint64_t)1 << 33)
        return -EINVAL;
    v = (u & 1) ? -(int64_t)((u + 1) >> 1) : (int64_t)n + (int64_t)(u >> 1);
    if (v < INT32_MIN || v > INT32_MAX)
        return -EINVAL;
    *val = (int32_t)v;
    return 0;
}

int
rans_dec_symbol_lut(struct rans_dec *d, const uint32_t *cdf, const uint16_t *lut,
                    int n, int32_t *val)
{
    uint32_t count, nib, target = d->x & RANS_MASK;
    uint64_t u = 0;
    int64_t v;
    int sym, ret;

    /* The LUT names a symbol whose interval starts at or before the bucket.
     * Walk forward until the interval really contains target; for a table
     * built at 4-bit resolution that is at most a handful of steps, and
     * usually zero. */
    sym = lut[target >> RANS_LUT_SHIFT];
    while (sym < n && cdf[sym + 1] <= target)
        sym++;

    ret = rans_dec_advance(d, cdf[sym], cdf[sym + 1] - cdf[sym]);
    if (ret)
        return ret;
    if (sym < n) {
        *val = sym;
        return 0;
    }

    ret = rans_dec_bypass(d, &count);
    if (ret)
        return ret;
    count++;
    for (uint32_t i = 0; i < count; i++) {
        ret = rans_dec_bypass(d, &nib);
        if (ret)
            return ret;
        u |= (uint64_t)nib << (RANS_BYPASS_BITS * i);
    }
    if (u > (uint64_t)1 << 33)
        return -EINVAL;
    v = (u & 1) ? -(int64_t)((u + 1) >> 1) : (int64_t)n + (int64_t)(u >> 1);
    if (v < INT32_MIN || v > INT32_MAX)
        return -EINVAL;
    *val = (int32_t)v;
    return 0;
}

void
rans_enc_init(struct rans_enc *e)
{
    e->syms = NULL;
    e->count = e->cap = 0;
}

void
rans_enc_free(struct rans_enc *e)
{
    free(e->syms);
    rans_enc_init(e);
}

static int
rans_enc_put(struct rans_enc *e, uint32_t start, uint32_t freq)
{
    if (e->count == e->cap) {
        size_t cap = e->cap ? e->cap * 2 : 1024;
        struct rans_sym *s;
        if (cap > SIZE_MAX / 2 / sizeof(*s))
            return -ENOMEM;
        s = realloc(e->syms, cap * sizeof(*s));
        if (!s)
            return -ENOMEM;
        e->syms = s;
        e->cap = cap;
    }
    e->syms[e->count].start = start;
    e->syms[e->count].freq = freq;
    e->count++;
    return 0;
}

int
rans_enc_symbol(struct rans_enc *e, const uint32_t *cdf, int n, int32_t val)
{
    uint8_t nibs[RANS_MAX_NIBBLES];
    uint64_t u;
    int cnt = 0, ret;

    if (val >= 0 && val < n)
        return rans_enc_put(e, cdf[val], cdf[val + 1] - cdf[val]);

    ret = rans_enc_put(e, cdf[n], cdf[n + 1] - cdf[n]);
    if (ret)
        return ret;
    u = val < 0 ? (uint64_t)(-2 * (int64_t)val - 1) : 2 * (uint64_t)((int64_t)val - n);
    do {
        nibs[cnt++] = u & ((1u << RANS_BYPASS_BITS) - 1);
        u >>= RANS_BYPASS_BITS;
    } while (u);
    ret = rans_enc_put(e, (uint32_t)(cnt - 1) * RANS_BYPASS_FREQ, RANS_BYPASS_FREQ);
    for (int i = 0; i < cnt && !ret; i++)
        ret = rans_enc_put(e, nibs[i] * RANS_BYPASS_FREQ, RANS_BYPASS_FREQ);
    return ret;
}

int
rans_enc_finish(struct rans_enc *e, uint8_t **out, size_t *len)
{
    /* x < 2^31 before renormalising and x_max >= 2^15, so a symbol emits
     * at most two bytes */
    size_t size;
    uint8_t *buf, *p;
    uint32_t x = RANS_L;

    *out = NULL;
    *len = 0;
    if (e->count > (SIZE_MAX - 4) / 2) {
        rans_enc_free(e);
        return -ENOMEM;
    }
    size = e->count * 2 + 4;
    buf = malloc(size);
    if (!buf) {
        rans_enc_free(e);
        return -ENOMEM;
    }
    p = buf + size;
    for (size_t i = e->count; i-- > 0;) {
        uint32_t start = e->syms[i].start, freq = e->syms[i].freq;
        uint64_t x_max = (uint64_t)((RANS_L >> RANS_PRECISION) << 8) * freq;
        while (x >= x_max) {
            *--p = x & 0xff;
            x >>= 8;
        }
        x = ((x / freq) << RANS_PRECISION) + x % freq + start;
    }
    p -= 4;
    p[0] = x >> 24;
    p[1] = x >> 16;
    p[2] = x >> 8;
    p[3] = x;

    *len = (size_t)(buf + size - p);
    memmove(buf, p, *len);
    *out = buf;
    rans_enc_free(e);
    return 0;
}
