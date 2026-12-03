/* Pieces shared by the arch 1 and arch 2 decoders: .bin parsing, the conv /
 * GDN / sub-pixel primitives, and the entropy tables.  See nic_internal.h. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "nic_internal.h"
#include "rans.h"


int
nic_dtype_size(int dtype)
{
    switch (dtype) {
    case NIC_DT_F32: return 4;
    case NIC_DT_I32: return 4;
    case NIC_DT_I8:  return 1;
    case NIC_DT_I64: return 8;
    default:         return 0;
    }
}

int
nic_dtype_ok(int dtype)
{
    return nic_dtype_size(dtype) != 0;
}

uint32_t
nic_rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int
nic_parse_dir(const uint8_t *buf, size_t len, struct tensor_dir *dir)
{
    size_t pos = 0, total = 0;
    int parsed = 0;

    memset(dir, 0, sizeof(*dir));
    /* one or more consecutive NICW blocks: the float model, then optionally the
     * integer scale-path block that intscale.export_scale_net_bytes appends */
    while (pos < len) {
        uint32_t count, i;

        if (len - pos < NIC_MODEL_HEADER_LEN || memcmp(buf + pos, NIC_MODEL_MAGIC, 4) ||
            nic_rd_le32(buf + pos + 4) != NIC_MODEL_VERSION)
            return -EINVAL;
        count = nic_rd_le32(buf + pos + 8);
        if (count > (uint32_t)(NIC_MAX_TENSORS - dir->count))
            return -EINVAL;
        pos += NIC_MODEL_HEADER_LEN;
        for (i = 0; i < count; i++) {
            struct tensor *t = &dir->t[dir->count];
            size_t nlen, bytes;

            if (len - pos < 2)
                return -EINVAL;
            nlen = (size_t)buf[pos] | (size_t)buf[pos + 1] << 8;
            pos += 2;
            if (nlen == 0 || nlen >= sizeof(t->name) || len - pos < nlen + 2)
                return -EINVAL;
            memcpy(t->name, buf + pos, nlen);
            t->name[nlen] = '\0';
            pos += nlen;
            t->dtype = buf[pos];
            t->ndim = buf[pos + 1];
            pos += 2;
            if (!nic_dtype_ok(t->dtype) || t->ndim < 1 ||
                t->ndim > NIC_MAX_NDIM || len - pos < (size_t)t->ndim * 4)
                return -EINVAL;
            t->count = 1;
            for (int d = 0; d < t->ndim; d++) {
                t->dims[d] = nic_rd_le32(buf + pos);
                pos += 4;
                if (t->dims[d] == 0 || t->dims[d] > (1u << 28) / t->count)
                    return -EINVAL;
                t->count *= t->dims[d];
            }
            bytes = t->count * (size_t)nic_dtype_size(t->dtype);
            if (len - pos < bytes)
                return -EINVAL;
            t->data = buf + pos;
            pos += bytes;
            dir->count++;
        }
        parsed++;
        total = pos;
    }
    dir->end = total;
    return parsed > 0 ? 0 : -EINVAL;
}

const struct tensor *
nic_find(const struct tensor_dir *dir, const char *name, int dtype, int ndim,
         const uint32_t *dims)
{
    for (int i = 0; i < dir->count; i++) {
        const struct tensor *t = &dir->t[i];
        if (strcmp(t->name, name))
            continue;
        if (t->dtype != dtype || (ndim >= 0 && t->ndim != ndim))
            return NULL;
        for (int d = 0; dims && d < ndim; d++) {
            if (t->dims[d] != dims[d])
                return NULL;
        }
        return t;
    }
    return NULL;
}

float *
nic_copy_f32(const struct tensor *t)
{
    float *f = malloc(t->count * sizeof(*f));
    if (!f)
        return NULL;
    for (size_t i = 0; i < t->count; i++) {
        uint32_t u = nic_rd_le32(t->data + 4 * i);
        memcpy(&f[i], &u, 4);
    }
    return f;
}

int32_t *
nic_copy_i32(const struct tensor *t)
{
    int32_t *v = malloc(t->count * sizeof(*v));
    if (!v)
        return NULL;
    for (size_t i = 0; i < t->count; i++)
        v[i] = (int32_t)nic_rd_le32(t->data + 4 * i);
    return v;
}

/* fetch "<prefix>.weight" / "<prefix>.bias" as (cout, cin, k, k) / (cout,) */
/* weight tensor for "<prefix>.weight": either fp32, or (when the model was
 * exported quantised) int8 "<prefix>.wq" plus a per-output-channel
 * "<prefix>.wscale".  Returns a malloc'ed fp32 copy either way. */
static float *
load_weight(const struct tensor_dir *dir, const char *prefix, int cout, int cin, int k,
            int *dims_ok)
{
    char name[96];
    uint32_t wd[4] = {(uint32_t)cout, (uint32_t)cin, (uint32_t)k, (uint32_t)k};
    const struct tensor *w;

    snprintf(name, sizeof(name), "%s.weight", prefix);
    w = nic_find(dir, name, DT_F32, 4, wd);
    if (w) {
        *dims_ok = 1;
        return nic_copy_f32(w);
    }
    snprintf(name, sizeof(name), "%s.wq", prefix);
    w = nic_find(dir, name, DT_I8, 4, wd);
    if (!w) {
        *dims_ok = 0;
        return NULL;
    }
    snprintf(name, sizeof(name), "%s.wscale", prefix);
    {
        uint32_t sd[1] = {(uint32_t)cout};
        const struct tensor *s = nic_find(dir, name, DT_F32, 1, sd);
        float *out;
        if (!s) {
            *dims_ok = 0;
            return NULL;
        }
        out = malloc(w->count * sizeof(float));
        if (!out) {
            *dims_ok = 1;
            return NULL;
        }
        for (size_t o = 0; o < (size_t)cout; o++) {
            uint32_t u = nic_rd_le32(s->data + 4 * o);
            float sc;
            memcpy(&sc, &u, 4);
            for (size_t j = 0; j < (size_t)cin * k * k; j++)
                out[o * cin * k * k + j] = (float)(int8_t)w->data[o * cin * k * k + j] * sc;
        }
        *dims_ok = 1;
        return out;
    }
}

int
nic_load_conv(const struct tensor_dir *dir, const char *prefix, int cout, int cin, int k,
              struct nic_conv *cv)
{
    char name[64];
    uint32_t bd[1] = {(uint32_t)cout};
    const struct tensor *b;
    int dims_ok = 0;
    float *w;

    memset(cv, 0, sizeof(*cv));
    w = load_weight(dir, prefix, cout, cin, k, &dims_ok);
    if (!dims_ok)
        return -EINVAL;
    snprintf(name, sizeof(name), "%s.bias", prefix);
    b = nic_find(dir, name, DT_F32, 1, bd);
    if (!w || !b) {
        free(w);
        return w ? -EINVAL : -ENOMEM;
    }
    cv->cout = cout;
    cv->cin = cin;
    cv->k = k;
    cv->w = w;
    cv->b = nic_copy_f32(b);
    return cv->b ? 0 : -ENOMEM;
}

void
nic_free_conv(struct nic_conv *cv)
{
    free(cv->w);
    free(cv->b);
    cv->w = cv->b = NULL;
}

int
nic_load_gdn(const struct tensor_dir *dir, const char *prefix, int ch, struct nic_gdn *g)
{
    char name[64];
    uint32_t d[2] = {(uint32_t)ch, (uint32_t)ch};
    const struct tensor *beta, *gamma;

    memset(g, 0, sizeof(*g));
    snprintf(name, sizeof(name), "%s.beta", prefix);
    beta = nic_find(dir, name, DT_F32, 1, d);
    snprintf(name, sizeof(name), "%s.gamma", prefix);
    gamma = nic_find(dir, name, DT_F32, 2, d);
    if (!beta || !gamma)
        return -EINVAL;
    g->ch = ch;
    g->beta = nic_copy_f32(beta);
    g->gamma = nic_copy_f32(gamma);
    return g->beta && g->gamma ? 0 : -ENOMEM;
}

int
nic_load_tables(const struct tensor_dir *dir, const char *prefix, int count, struct nic_tables *tb)
{
    char name[64];
    uint32_t d[1] = {(uint32_t)count};
    const struct tensor *off, *lens, *cdfs;
    int32_t *len = NULL;
    size_t pos = 0;
    int ret = -EINVAL;

    memset(tb, 0, sizeof(*tb));
    snprintf(name, sizeof(name), "%s.offsets", prefix);
    off = nic_find(dir, name, DT_I32, 1, d);
    snprintf(name, sizeof(name), "%s.cdf_len", prefix);
    lens = nic_find(dir, name, DT_I32, 1, d);
    snprintf(name, sizeof(name), "%s.cdfs", prefix);
    cdfs = nic_find(dir, name, DT_I32, 1, NULL);
    if (!off || !lens || !cdfs)
        return -EINVAL;

    tb->count = count;
    tb->offsets = nic_copy_i32(off);
    tb->n = malloc(count * sizeof(*tb->n));
    tb->cdf = malloc(count * sizeof(*tb->cdf));
    tb->store = (uint32_t *)nic_copy_i32(cdfs);
    len = nic_copy_i32(lens);
    if (!tb->offsets || !tb->n || !tb->cdf || !tb->store || !len) {
        ret = -ENOMEM;
        goto out;
    }
    for (int i = 0; i < count; i++) {
        if (len[i] < 2 || (size_t)len[i] > cdfs->count - pos)
            goto out;
        tb->n[i] = len[i] - 2;
        tb->cdf[i] = tb->store + pos;
        if (rans_cdf_check(tb->cdf[i], tb->n[i]))
            goto out;
        pos += (size_t)len[i];
    }
    ret = pos == cdfs->count ? 0 : -EINVAL;
    if (ret)
        goto out;
    /* One LUT per table.  A bucket maps to the symbol whose interval contains
     * the bucket's first value; rans_dec_symbol_lut starts there and walks
     * forward, which is at most a symbol or two for any CDF that is not
     * extremely skewed. */
    {
        size_t total = (size_t)count * RANS_LUT_SIZE;
        tb->lut = malloc(total * sizeof(*tb->lut));
        if (!tb->lut) {
            ret = -ENOMEM;
            goto out;
        }
        for (int i = 0; i < count; i++) {
            uint16_t *l = tb->lut + (size_t)i * RANS_LUT_SIZE;
            const uint32_t *cdf = tb->cdf[i];
            int n = tb->n[i], s = 0;
            for (unsigned b = 0; b < RANS_LUT_SIZE; b++) {
                uint32_t target = b << RANS_LUT_SHIFT;
                while (s < n && cdf[s + 1] <= target)
                    s++;
                l[b] = (uint16_t)s;
            }
        }
    }
out:
    free(len);
    return ret;
}

void
nic_free_tables(struct nic_tables *tb)
{
    free(tb->offsets);
    free(tb->n);
    free(tb->cdf);
    free(tb->store);
    free(tb->lut);
    memset(tb, 0, sizeof(*tb));
}

/* -------------------------------------------------------------- layers */

static void
conv2d_scalar(const struct nic_conv *cv, const float *in, int H, int W, float *out)
{
    size_t plane = (size_t)H * W;
    int k = cv->k, p = k / 2;

    for (int o = 0; o < cv->cout; o++) {
        float *op = out + o * plane;
        for (size_t i = 0; i < plane; i++)
            op[i] = cv->b[o];
        for (int c = 0; c < cv->cin; c++) {
            const float *ip = in + c * plane;
            const float *wk = cv->w + ((size_t)o * cv->cin + c) * k * k;
            for (int ky = 0; ky < k; ky++) {
                int dy = ky - p;
                for (int kx = 0; kx < k; kx++) {
                    int dx = kx - p;
                    int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? W - dx : W;
                    float wv = wk[ky * k + kx];
                    for (int y = 0; y < H; y++) {
                        int iy = y + dy;
                        const float *ir;
                        float *orow;
                        if (iy < 0 || iy >= H)
                            continue;
                        ir = ip + (size_t)iy * W + dx;
                        orow = op + (size_t)y * W;
                        for (int x = x0; x < x1; x++)
                            orow[x] += wv * ir[x];
                    }
                }
            }
        }
    }
}

#if defined(__AVX2__)
/* Output channels in blocks: one pass over the input plane feeds every output
 * in the block, so an input pixel is loaded once per block instead of once per
 * output.  Without this the 1x1 convolutions in the residual blocks stream the
 * whole plane per (o,c) pair and run at a tenth of the arithmetic peak.  The
 * accumulator order is unchanged, so results match the per-output loop. */
#define CONV_OB 8

static void
conv2d_avx2(const struct nic_conv *cv, const float *in, int H, int W, float *out)
{
    size_t plane = (size_t)H * W;
    int k = cv->k, p = k / 2;

    for (int o0 = 0; o0 < cv->cout; o0 += CONV_OB) {
        int ob = cv->cout - o0 < CONV_OB ? cv->cout - o0 : CONV_OB;

        for (int j = 0; j < ob; j++) {
            float *op = out + (size_t)(o0 + j) * plane;
            __m256 vb = _mm256_set1_ps(cv->b[o0 + j]);
            size_t i = 0;
            for (; i + 8 <= plane; i += 8)
                _mm256_storeu_ps(op + i, vb);
            for (; i < plane; i++)
                op[i] = cv->b[o0 + j];
        }

        for (int c = 0; c < cv->cin; c++) {
            const float *ip = in + (size_t)c * plane;
            for (int ky = 0; ky < k; ky++) {
                int dy = ky - p;
                for (int kx = 0; kx < k; kx++) {
                    int dx = kx - p;
                    int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? W - dx : W;
                    int span = x1 - x0;
                    __m256 vw[CONV_OB];
                    if (span <= 0)
                        continue;
                    for (int j = 0; j < ob; j++)
                        vw[j] = _mm256_set1_ps(
                            cv->w[((size_t)(o0 + j) * cv->cin + c) * k * k + ky * k + kx]);
                    for (int y = 0; y < H; y++) {
                        int iy = y + dy;
                        const float *ir;
                        int x;
                        if (iy < 0 || iy >= H)
                            continue;
                        ir = ip + (size_t)iy * W + dx;
                        for (x = 0; x + 8 <= span; x += 8) {
                            __m256 vi = _mm256_loadu_ps(ir + x0 + x);
                            for (int j = 0; j < ob; j++) {
                                float *orow = out + (size_t)(o0 + j) * plane +
                                              (size_t)y * W + x0 + x;
                                _mm256_storeu_ps(orow,
                                                 _mm256_fmadd_ps(vi, vw[j],
                                                                 _mm256_loadu_ps(orow)));
                            }
                        }
                        for (; x < span; x++) {
                            float v = ir[x0 + x];
                            for (int j = 0; j < ob; j++)
                                out[(size_t)(o0 + j) * plane + (size_t)y * W + x0 + x] +=
                                    v * cv->w[((size_t)(o0 + j) * cv->cin + c) * k * k +
                                              ky * k + kx];
                        }
                    }
                }
            }
        }
    }
}
#endif

void
nic_conv2d(const struct nic_conv *cv, const float *in, int H, int W, float *out)
{
#if defined(__AVX2__)
    static int scalar = -1;
    if (scalar < 0)
        scalar = getenv("NIC_NO_SIMD") != NULL;
    if (scalar) {
        conv2d_scalar(cv, in, H, W, out);
        return;
    }
    conv2d_avx2(cv, in, H, W, out);
#else
    conv2d_scalar(cv, in, H, W, out);
#endif
}

/* PixelShuffle(2) over a convolution result the caller already has.  Split
 * out so a caller that runs the conv somewhere else (the Vulkan path) does
 * not have to recompute it. */
float *
nic_subpel_from(const float *conv, const struct nic_conv *cv, int h, int w)
{
    int ch = cv->cout / 4;
    size_t plane = (size_t)h * w;
    const float *tmp = conv;
    float *out = malloc((size_t)cv->cout * plane * sizeof(float));

    if (!out)
        return NULL;
    for (int c = 0; c < ch; c++) {
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 2; j++) {
                const float *src = tmp + (size_t)(4 * c + 2 * i + j) * plane;
                float *dst = out + (size_t)c * plane * 4;
                for (int y = 0; y < h; y++) {
                    float *drow = dst + (size_t)(2 * y + i) * (2 * w) + j;
                    for (int x = 0; x < w; x++)
                        drow[2 * x] = src[(size_t)y * w + x];
                }
            }
        }
    }
    return out;
}

float *
nic_subpel(const struct nic_conv *cv, const float *in, int *H, int *W)
{
    int h = *H, w = *W;
    float *tmp = malloc((size_t)cv->cout * (size_t)h * w * sizeof(float));
    float *out;

    if (!tmp)
        return NULL;
    nic_conv2d(cv, in, h, w, tmp);
    out = nic_subpel_from(tmp, cv, h, w);
    free(tmp);
    if (!out)
        return NULL;
    *H = 2 * h;
    *W = 2 * w;
    return out;
}

void
nic_relu(float *x, size_t n)
{
    for (size_t i = 0; i < n; i++)
        x[i] = x[i] > 0.0f ? x[i] : 0.0f;
}

int
nic_igdn(const struct nic_gdn *g, float *x, size_t plane)
{
    float *ab = malloc((size_t)g->ch * plane * sizeof(float));
    float *norm = malloc(plane * sizeof(float));

    if (!ab || !norm) {
        free(ab);
        free(norm);
        return -ENOMEM;
    }
    for (size_t i = 0; i < (size_t)g->ch * plane; i++)
        ab[i] = fabsf(x[i]);
    for (int i = 0; i < g->ch; i++) {
        for (size_t p = 0; p < plane; p++)
            norm[p] = g->beta[i];
        for (int j = 0; j < g->ch; j++) {
            float gv = g->gamma[(size_t)i * g->ch + j];
            const float *aj = ab + (size_t)j * plane;
            for (size_t p = 0; p < plane; p++)
                norm[p] += gv * aj[p];
        }
        for (size_t p = 0; p < plane; p++)
            x[(size_t)i * plane + p] *= norm[p];
    }
    free(ab);
    free(norm);
    return 0;
}

/* -------------------------------------------------------------- entropy */

int
nic_load_entropy(const struct tensor_dir *dir, struct nic_model *m)
{
    const struct tensor *t;
    uint32_t d[1];
    int ret;

    d[0] = (uint32_t)m->N;
    t = nic_find(dir, "eb.medians", DT_F32, 1, d);
    if (!t || !(m->eb_medians = nic_copy_f32(t)))
        return -EINVAL;
    if ((ret = nic_load_tables(dir, "eb", m->N, &m->eb)))
        return ret;

    t = nic_find(dir, "gc.scale_table", DT_F32, 1, NULL);
    if (!t || t->count > RANS_TOTAL || !(m->scales = nic_copy_f32(t)))
        return -EINVAL;
    return nic_load_tables(dir, "gc", (int)t->count, &m->gc);
}
