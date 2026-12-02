/* Integer scale path for arch 2: int8 convolutions with int32 accumulation and
 * a fixed-point requantisation, bit-compatible with python/nic/intmodel.py.
 *
 * Why not float: the scale that picks a CDF table must be identical in the
 * encoder (Python) and the decoder (here).  Float convolution differs between
 * the two by ~4e-6 relative, enough to cross a table boundary on a real
 * picture.  Integer accumulation is exact and order-independent, and the only
 * int<->float steps are single IEEE operations (quantise the input, dequantise
 * the output), which round identically.  See python/nic/intmodel.py.
 */
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "nic_internal.h"
#include "nic_int.h"

#define FRAC_BITS 31

/* ---------------------------------------------------------------- parse */

static float *
get_f32(const struct tensor_dir *dir, const char *name, size_t *n)
{
    const struct tensor *t = nic_find(dir, name, NIC_DT_F32, -1, NULL);
    if (!t)
        return NULL;
    if (n)
        *n = t->count;
    return nic_copy_f32(t);
}

static uint8_t *
get_i8(const struct tensor_dir *dir, const char *name, size_t *n)
{
    const struct tensor *t = nic_find(dir, name, NIC_DT_I8, -1, NULL);
    if (!t)
        return NULL;
    *n = t->count;
    uint8_t *d = malloc(t->count);
    if (d)
        memcpy(d, t->data, t->count);
    return d;
}

static int64_t *
get_i64(const struct tensor_dir *dir, const char *name, size_t *n)
{
    const struct tensor *t = nic_find(dir, name, NIC_DT_I64, -1, NULL);
    if (!t)
        return NULL;
    int64_t *v = malloc(t->count * sizeof(*v));
    if (!v)
        return NULL;
    for (size_t i = 0; i < t->count; i++) {
        const uint8_t *p = t->data + 8 * i;
        uint64_t u = 0;
        for (int b = 7; b >= 0; b--)
            u = (u << 8) | p[b];
        v[i] = (int64_t)u;
    }
    *n = t->count;
    return v;
}

static int
load_chain(const struct tensor_dir *dir, const char *cname, int nlayers,
           struct nic_int_chain *ch)
{
    ch->nlayers = nlayers;
    ch->layer = calloc((size_t)nlayers, sizeof(*ch->layer));
    if (!ch->layer)
        return -ENOMEM;
    for (int i = 0; i < nlayers; i++) {
        char n[96];
        struct nic_int_layer *L = &ch->layer[i];
        size_t cnt = 0;

        snprintf(n, sizeof(n), "%s.%d.wq", cname, i);
        const struct tensor *tw = nic_find(dir, n, NIC_DT_I8, 4, NULL);
        if (!tw)
            return -EINVAL;
        L->cout = (int)tw->dims[0];
        L->cin = (int)tw->dims[1];
        L->kh = (int)tw->dims[2];
        L->kw = (int)tw->dims[3];
        L->wq = (int8_t *)get_i8(dir, n, &cnt);
        snprintf(n, sizeof(n), "%s.%d.wscale", cname, i);
        L->wscale = get_f32(dir, n, &cnt);
        snprintf(n, sizeof(n), "%s.%d.bq", cname, i);
        const struct tensor *tb = nic_find(dir, n, NIC_DT_I32, 1, NULL);
        L->bq = tb ? nic_copy_i32(tb) : NULL;
        snprintf(n, sizeof(n), "%s.%d.mult", cname, i);
        L->mult = get_i64(dir, n, &cnt);
        snprintf(n, sizeof(n), "%s.%d.iscale", cname, i);
        float *is = get_f32(dir, n, &cnt);
        snprintf(n, sizeof(n), "%s.%d.oscale", cname, i);
        float *os = get_f32(dir, n, &cnt);
        snprintf(n, sizeof(n), "%s.%d.kick", cname, i);
        const struct tensor *tk = nic_find(dir, n, NIC_DT_I32, 1, NULL);
        if (!L->wq || !L->wscale || !L->bq || !L->mult || !is || !os || !tk)
            return -EINVAL;
        L->in_scale = is[0];
        L->out_scale = os[0];
        free(is);
        free(os);
        {
            int kick = (int32_t)nic_rd_le32(tk->data);
            L->subpel = kick & 1;
            L->relu = (kick >> 1) & 1;
        }
        /* geometry: stride/pad/groups are all 1 / k/2 / 1 for these convs */
        L->stride = 1;
        L->pad = L->kh / 2;
        L->groups = 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- load */

static const char *const HS_CHAIN = "hs";
static int chain_layers_hs = 3;

int
nic_int_present(const struct tensor_dir *dir)
{
    return nic_find(dir, "intmeta", NIC_DT_I32, 1, NULL) != NULL;
}

int
nic_int_load(const struct tensor_dir *dir, struct nic_int_net *net)
{
    int ret = -EINVAL, k;

    if (!dir || !net)
        return -EINVAL;
    memset(net, 0, sizeof(*net));
    {
        const struct tensor *m = nic_find(dir, "intmeta", NIC_DT_I32, 1, NULL);
        if (!m || m->count < 5 + 1)
            goto out;
        const int32_t *v = (const int32_t *)(const void *)m->data;   /* LE, but read below */
        net->M = (int32_t)nic_rd_le32(m->data);
        net->N = (int32_t)nic_rd_le32(m->data + 4);
        net->ctx = (int32_t)nic_rd_le32(m->data + 8);
        net->hidden = (int32_t)nic_rd_le32(m->data + 12);
        net->ngroups = (int32_t)nic_rd_le32(m->data + 16);
        if (net->ngroups < 1 || net->ngroups > NIC_INT_MAX_GROUPS ||
            m->count != (size_t)(5 + net->ngroups))
            goto out;
        for (k = 0; k < net->ngroups; k++)
            net->groups[k] = (int32_t)nic_rd_le32(m->data + 20 + 4 * k);
        (void)v;
    }
    if ((ret = load_chain(dir, HS_CHAIN, chain_layers_hs, &net->hs)))
        goto out;
    for (k = 0; k < net->ngroups; k++) {
        char n[32];
        if (k) {
            snprintf(n, sizeof(n), "cc%d", k - 1);
            if ((ret = load_chain(dir, n, 2, &net->cc[k])))
                goto out;
        }
        snprintf(n, sizeof(n), "sc%d", k);
        if ((ret = load_chain(dir, n, 1, &net->sc[k])))
            goto out;
        snprintf(n, sizeof(n), "head%d", k);
        if ((ret = load_chain(dir, n, 3, &net->head[k])))
            goto out;
    }
    ret = 0;
out:
    if (ret)
        nic_int_free(net);
    return ret;
}

static void free_chain(struct nic_int_chain *ch)
{
    for (int i = 0; i < ch->nlayers; i++) {
        free(ch->layer[i].wq);
        free(ch->layer[i].wscale);
        free(ch->layer[i].bq);
        free(ch->layer[i].mult);
    }
    free(ch->layer);
    ch->layer = NULL;
    ch->nlayers = 0;
}

void
nic_int_free(struct nic_int_net *net)
{
    free_chain(&net->hs);
    for (int k = 0; k < NIC_INT_MAX_GROUPS; k++) {
        free_chain(&net->cc[k]);
        free_chain(&net->sc[k]);
        free_chain(&net->head[k]);
    }
}

/* ------------------------------------------------------------- compute */

/* quantise a float plane to int8 with a per-tensor scale: one division, rint */
static void
quantise(const float *in, int8_t *out, size_t n, float s)
{
    for (size_t i = 0; i < n; i++) {
        float v = rintf(in[i] / s);
        if (v < -127.0f) v = -127.0f;
        if (v > 127.0f) v = 127.0f;
        out[i] = (int8_t)v;
    }
}

/* int32 accumulator -> int8 via a 64-bit multiply and round-half-to-even shift */
static int8_t
requant(int32_t acc, int64_t mult)
{
    int64_t v = (int64_t)acc * mult;
    int64_t half = (int64_t)1 << (FRAC_BITS - 1);
    int64_t q = (v + half - ((v >> FRAC_BITS) & 1)) >> FRAC_BITS;
    if (q < -127) q = -127;
    if (q > 127) q = 127;
    return (int8_t)q;
}

/* one int8 conv, stride 1, zero padding k/2, planar; acc = sum wq*xq + bq */
#if defined(__AVX2__)
__attribute__((unused))
#endif
static void
conv_int_scalar(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
    size_t plane = (size_t)H * W;
    int k = L->kh, p = k / 2;

    for (int o = 0; o < L->cout; o++) {
        int32_t *op = acc + (size_t)o * plane;
        int32_t b = L->bq[o];
        for (size_t i = 0; i < plane; i++)
            op[i] = b;
        for (int c = 0; c < L->cin; c++) {
            const int8_t *ip = in + (size_t)c * plane;
            const int8_t *wk = L->wq + ((size_t)o * L->cin + c) * (size_t)k * k;
            for (int ky = 0; ky < k; ky++) {
                int dy = ky - p;
                for (int kx = 0; kx < k; kx++) {
                    int dx = kx - p;
                    int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? W - dx : W;
                    int wv = wk[ky * k + kx];
                    if (!wv)
                        continue;
                    for (int y = 0; y < H; y++) {
                        int iy = y + dy;
                        if (iy < 0 || iy >= H)
                            continue;
                        const int8_t *ir = ip + (size_t)iy * W + dx;
                        int32_t *orow = op + (size_t)y * W;
                        for (int x = x0; x < x1; x++)
                            orow[x] += wv * ir[x];
                    }
                }
            }
        }
    }
}

#if defined(__AVX2__)
/* Same arithmetic as conv_int_scalar, eight pixels at a time.  int8 x int8
 * widened to int32 and accumulated is exact and matches the scalar order the
 * accumulator does not care about, so results are identical. */
static void
conv_int_avx2(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
    size_t plane = (size_t)H * W;
    int k = L->kh, p = k / 2;

    for (int o = 0; o < L->cout; o++) {
        int32_t *op = acc + (size_t)o * plane;
        int32_t b = L->bq[o];
        size_t i = 0;
        __m256i vb = _mm256_set1_epi32(b);
        for (; i + 8 <= plane; i += 8)
            _mm256_storeu_si256((__m256i *)(op + i), vb);
        for (; i < plane; i++)
            op[i] = b;

        for (int c = 0; c < L->cin; c++) {
            const int8_t *ip = in + (size_t)c * plane;
            const int8_t *wk = L->wq + ((size_t)o * L->cin + c) * (size_t)k * k;
            for (int ky = 0; ky < k; ky++) {
                int dy = ky - p;
                for (int kx = 0; kx < k; kx++) {
                    int dx = kx - p;
                    int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? W - dx : W;
                    int wv = wk[ky * k + kx];
                    if (!wv)
                        continue;
                    __m256i vw = _mm256_set1_epi32(wv);
                    int span = x1 - x0;
                    for (int y = 0; y < H; y++) {
                        int iy = y + dy;
                        const int8_t *ir;
                        int32_t *orow;
                        int x;
                        if (iy < 0 || iy >= H)
                            continue;
                        ir = ip + (size_t)iy * W + dx;
                        orow = op + (size_t)y * W;
                        for (x = 0; x + 8 <= span; x += 8) {
                            /* 8 int8 -> 8 int32, times wv, add into orow */
                            __m128i b8 = _mm_loadl_epi64((const __m128i *)(ir + x0 + x));
                            __m256i vx = _mm256_cvtepi8_epi32(b8);
                            __m256i vo = _mm256_loadu_si256((__m256i *)(orow + x0 + x));
                            vo = _mm256_add_epi32(vo, _mm256_mullo_epi32(vx, vw));
                            _mm256_storeu_si256((__m256i *)(orow + x0 + x), vo);
                        }
                        for (; x < span; x++)
                            orow[x0 + x] += wv * ir[x0 + x];
                    }
                }
            }
        }
    }
}
#endif

static void
conv_int(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
#if defined(__AVX2__)
    /* NIC_NO_SIMD forces the scalar path, for A/B correctness checks */
    static int scalar = -1;
    if (scalar < 0)
        scalar = getenv("NIC_NO_SIMD") != NULL;
    if (!scalar) {
        conv_int_avx2(L, in, H, W, acc);
        return;
    }
#endif
    conv_int_scalar(L, in, H, W, acc);
}

/* PixelShuffle(2) on int8 planar (C x H x W) -> (C/4 x 2H x 2W) */
static int8_t *
pixel_shuffle(const int8_t *in, int C, int H, int W, int *oH, int *oW)
{
    int ch = C / 4, h = H, w = W;
    size_t plane = (size_t)h * w;
    int8_t *out = malloc((size_t)ch * (2 * h) * (2 * w));
    if (!out)
        return NULL;
    for (int c = 0; c < ch; c++)
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 2; j++) {
                const int8_t *src = in + (size_t)(4 * c + 2 * i + j) * plane;
                int8_t *dst = out + (size_t)c * (2 * h) * (2 * w);
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++)
                        dst[(size_t)(2 * y + i) * (2 * w) + 2 * x + j] = src[(size_t)y * w + x];
            }
    *oH = 2 * h;
    *oW = 2 * w;
    return out;
}

float *
nic_int_run(const struct nic_int_chain *ch, const float *in, int H, int W,
            int *outH, int *outW)
{
    size_t n = (size_t)H * W * (ch->layer[0].cin);
    int8_t *cur = malloc(n);
    float *out = NULL;
    if (!cur)
        return NULL;
    quantise(in, cur, n, ch->layer[0].in_scale);
    int h = H, w = W, c = ch->layer[0].cin;

    for (int i = 0; i < ch->nlayers; i++) {
        const struct nic_int_layer *L = &ch->layer[i];
        size_t plane = (size_t)h * w;
        int32_t *acc = malloc((size_t)L->cout * plane * sizeof(*acc));
        int8_t *q = malloc((size_t)L->cout * plane);
        if (!acc || !q) {
            free(acc); free(q); free(cur);
            return NULL;
        }
        conv_int(L, cur, h, w, acc);
        for (int o = 0; o < L->cout; o++)
            for (size_t j = 0; j < plane; j++)
                q[(size_t)o * plane + j] = requant(acc[(size_t)o * plane + j], L->mult[o]);
        free(acc);
        free(cur);
        cur = NULL;

        /* PixelShuffle on the int8, then dequantise and ReLU in float */
        if (L->subpel) {
            int oh, ow;
            int8_t *ps = pixel_shuffle(q, L->cout, h, w, &oh, &ow);
            free(q);
            if (!ps)
                return NULL;
            q = ps;
            h = oh; w = ow; c = L->cout / 4;
            plane = (size_t)h * w;
        } else {
            c = L->cout;
        }
        {
            size_t nn = (size_t)c * plane;
            float *fl = malloc(nn * sizeof(*fl));
            if (!fl) {
                free(q);
                return NULL;
            }
            for (size_t j = 0; j < nn; j++)
                fl[j] = (float)q[j] * L->out_scale;
            if (L->relu)
                for (size_t j = 0; j < nn; j++)
                    if (fl[j] < 0.0f) fl[j] = 0.0f;

            if (i + 1 < ch->nlayers) {
                int8_t *q2 = malloc(nn);
                if (!q2) { free(fl); free(q); return NULL; }
                quantise(fl, q2, nn, ch->layer[i + 1].in_scale);
                free(fl);
                cur = q2;
            } else {
                out = fl;
            }
        }
        free(q);
    }
    *outH = h; *outW = w;
    return out;
}
