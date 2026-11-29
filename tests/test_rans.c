/* coding/rans.c against python/nic/rans.py: the golden stream in
 * rans_vectors.h was written by the Python reference (regenerate with
 * tests/gen_rans_vectors.py).  C must decode it and re-encode the same values
 * to the same bytes.  Then a C round trip over random tables, table
 * validation, truncated streams and garbage input. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rans.h"
#include "rans_vectors.h"

#define NVEC (sizeof(rv_value) / sizeof(rv_value[0]))

static uint32_t rnd_state = 1;

static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return rnd_state >> 1;
}

static int test_golden_decode(void)
{
    struct rans_dec d;

    for (size_t t = 0; t < sizeof(rv_n) / sizeof(rv_n[0]); t++) {
        if (rans_cdf_check(rv_cdfs[t], rv_n[t])) {
            printf("golden table %zu rejected\n", t);
            return -1;
        }
    }
    if (rans_dec_init(&d, rv_stream, sizeof(rv_stream)))
        return -1;
    for (size_t i = 0; i < NVEC; i++) {
        int32_t v;
        int t = rv_table[i];
        if (rans_dec_symbol(&d, rv_cdfs[t], rv_n[t], &v)) {
            printf("golden symbol %zu: decode error\n", i);
            return -1;
        }
        if (v != rv_value[i]) {
            printf("golden symbol %zu: %d, expected %d\n", i, v, rv_value[i]);
            return -1;
        }
    }
    /* the decoder ends where the encoder started, with every byte read */
    if (d.x != RANS_L || d.pos != sizeof(rv_stream)) {
        printf("golden end state %#x at %zu/%zu\n", d.x, d.pos, sizeof(rv_stream));
        return -1;
    }
    return 0;
}

static int test_golden_encode(void)
{
    struct rans_enc e;
    uint8_t *out;
    size_t len;
    int rc = 0;

    rans_enc_init(&e);
    for (size_t i = 0; i < NVEC; i++) {
        int t = rv_table[i];
        if (rans_enc_symbol(&e, rv_cdfs[t], rv_n[t], rv_value[i])) {
            rans_enc_free(&e);
            return -1;
        }
    }
    if (rans_enc_finish(&e, &out, &len))
        return -1;
    if (len != sizeof(rv_stream) || memcmp(out, rv_stream, len)) {
        printf("golden encode: %zu bytes, expected %zu, or content differs\n",
               len, sizeof(rv_stream));
        rc = -1;
    }
    free(out);
    return rc;
}

/* random table with n in-range symbols, every frequency >= 1 */
static void make_table(uint32_t *cdf, int n)
{
    uint32_t left = RANS_TOTAL - (uint32_t)(n + 1);

    cdf[0] = 0;
    for (int i = 0; i <= n; i++) {
        uint32_t extra = i == n ? left : (left ? rnd() % (left / 2 + 1) : 0);
        cdf[i + 1] = cdf[i] + 1 + extra;
        left -= extra;
    }
}

#define RT_TABLES 6
#define RT_SYMS   200000

static int test_roundtrip(void)
{
    static const int sizes[RT_TABLES] = {0, 1, 2, 9, 300, 3200};
    static uint32_t cdfs[RT_TABLES][3202];
    int32_t *vals = malloc(RT_SYMS * sizeof(*vals));
    uint8_t *tabs = malloc(RT_SYMS);
    struct rans_enc e;
    struct rans_dec d;
    uint8_t *out = NULL;
    size_t len;
    int rc = -1;

    if (!vals || !tabs)
        goto done;
    for (int t = 0; t < RT_TABLES; t++) {
        make_table(cdfs[t], sizes[t]);
        if (rans_cdf_check(cdfs[t], sizes[t])) {
            printf("random table %d rejected\n", t);
            goto done;
        }
    }
    rans_enc_init(&e);
    for (int i = 0; i < RT_SYMS; i++) {
        int t = rnd() % RT_TABLES, n = sizes[t];
        uint32_t r = rnd() % 100;
        int32_t v;
        if (r < 95 && n > 0)
            v = (int32_t)(rnd() % (uint32_t)n);
        else if (r < 98)
            v = (int32_t)(rnd() % 64) - 32 + (r & 1 ? n : 0);
        else
            v = (int32_t)(rnd() << 1 ^ rnd());
        if (i == 0)
            v = INT32_MIN;
        if (i == 1)
            v = INT32_MAX;
        vals[i] = v;
        tabs[i] = (uint8_t)t;
        if (rans_enc_symbol(&e, cdfs[t], n, v)) {
            rans_enc_free(&e);
            goto done;
        }
    }
    if (rans_enc_finish(&e, &out, &len) || rans_dec_init(&d, out, len))
        goto done;
    for (int i = 0; i < RT_SYMS; i++) {
        int32_t v;
        if (rans_dec_symbol(&d, cdfs[tabs[i]], sizes[tabs[i]], &v) || v != vals[i]) {
            printf("round trip symbol %d: got %d, expected %d\n", i, v, vals[i]);
            goto done;
        }
    }
    if (d.x != RANS_L || d.pos != len) {
        printf("round trip end state %#x at %zu/%zu\n", d.x, d.pos, len);
        goto done;
    }
    printf("round trip: %d symbols in %zu bytes\n", RT_SYMS, len);
    rc = 0;
done:
    free(out);
    free(vals);
    free(tabs);
    return rc;
}

static int test_cdf_check(void)
{
    static const uint32_t ok[] = {0, 100, RANS_TOTAL};
    static const uint32_t bad_start[] = {1, 100, RANS_TOTAL};
    static const uint32_t bad_end[] = {0, 100, RANS_TOTAL - 1};
    static const uint32_t zero_freq[] = {0, 100, 100, RANS_TOTAL};
    static const uint32_t escape_only[] = {0, RANS_TOTAL};

    if (rans_cdf_check(ok, 1) || rans_cdf_check(escape_only, 0))
        return -1;
    if (rans_cdf_check(bad_start, 1) != -EINVAL ||
        rans_cdf_check(bad_end, 1) != -EINVAL ||
        rans_cdf_check(zero_freq, 2) != -EINVAL ||
        rans_cdf_check(ok, -1) != -EINVAL ||
        rans_cdf_check(NULL, 1) != -EINVAL)
        return -1;
    return 0;
}

/* every proper prefix of the golden stream fails before the last symbol */
static int test_truncated(void)
{
    struct rans_dec d;
    uint8_t short_buf[3] = {0};

    if (rans_dec_init(&d, short_buf, sizeof(short_buf)) != -EINVAL)
        return -1;
    for (size_t cut = 4; cut < sizeof(rv_stream); cut++) {
        size_t i;
        uint8_t *buf = malloc(cut);   /* exact size, so ASan sees any overread */
        if (!buf)
            return -1;
        memcpy(buf, rv_stream, cut);
        rans_dec_init(&d, buf, cut);
        for (i = 0; i < NVEC; i++) {
            int32_t v;
            if (rans_dec_symbol(&d, rv_cdfs[rv_table[i]], rv_n[rv_table[i]], &v))
                break;
        }
        free(buf);
        if (i == NVEC) {
            printf("prefix of %zu bytes decoded completely\n", cut);
            return -1;
        }
    }
    return 0;
}

/* garbage must end in an error or in values, never out of bounds */
static int test_garbage(void)
{
    for (int round = 0; round < 2000; round++) {
        size_t len = 4 + rnd() % 64;
        uint8_t *buf = malloc(len);
        struct rans_dec d;
        if (!buf)
            return -1;
        for (size_t i = 0; i < len; i++)
            buf[i] = (uint8_t)(round & 1 ? rnd() : (rnd() & 1 ? 0xff : 0));
        rans_dec_init(&d, buf, len);
        for (int i = 0; i < 1000; i++) {
            int32_t v;
            int t = rnd() % 4;
            if (rans_dec_symbol(&d, rv_cdfs[t], rv_n[t], &v))
                break;
        }
        free(buf);
    }
    return 0;
}

int main(void)
{
    if (test_cdf_check()) {
        printf("cdf check failed\n");
        return -1;
    }
    printf("cdf check done\n");
    if (test_golden_decode())
        return -1;
    printf("golden decode done\n");
    if (test_golden_encode())
        return -1;
    printf("golden encode done\n");
    if (test_roundtrip())
        return -1;
    if (test_truncated())
        return -1;
    printf("truncated done\n");
    if (test_garbage())
        return -1;
    printf("garbage done\n");
    return 0;
}
