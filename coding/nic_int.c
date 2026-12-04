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

#if defined(FFPIC_HAVE_VULKAN_NIC)
#include "vk_nic.h"
#endif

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
        /* optional transposed weights for the NHWC path: (kh*kw, cout, cin) */
        snprintf(n, sizeof(n), "%s.%d.wqT", cname, i);
        {
            uint32_t td[3] = {(uint32_t)(L->kh * L->kw), (uint32_t)L->cout, (uint32_t)L->cin};
            if (nic_find(dir, n, NIC_DT_I8, 3, td)) {
                L->wqT = (int8_t *)get_i8(dir, n, &cnt);
                /* Per-filter weight sum, for the unsigned-activation kernels:
                 * wqT is (kh*kw, cout, cin) contiguous, so each output's cin
                 * values are a contiguous run at (kpos * cout + o) * cin. */
                if (L->wqT) {
                    size_t kk = (size_t)L->kh * L->kw;
                    L->wsum = calloc((size_t)L->cout, sizeof(*L->wsum));
                    if (!L->wsum)
                        return -ENOMEM;
                    for (int o = 0; o < L->cout; o++)
                        for (size_t kp = 0; kp < kk; kp++) {
                            const int8_t *row = L->wqT + (kp * L->cout + o) * (size_t)L->cin;
                            for (int c = 0; c < L->cin; c++)
                                L->wsum[o] += row[c];
                        }
                    /* 1x1 layers also get the VNNI broadcast operand built up
                     * front.  One 256-bit operand covers eight int32 lanes;
                     * across the eight pixels of a group, four channel lanes
                     * are used (lane*4 + c), so slot (c*4 + c) of every lane
                     * must hold weight c.  That is four weights each repeated
                     * eight times, laid out as 32 bytes per four-channel
                     * group.  Built once here instead of a load-and-broadcast
                     * per pixel group inside the kernel. */
                    if (kk == 1) {
                        int npk = (L->cin + 3) / 4;     /* four-channel groups */
                        L->wpack = malloc((size_t)L->cout * (size_t)npk * 32);
                        if (!L->wpack)
                            return -ENOMEM;
                        for (int o = 0; o < L->cout; o++) {
                            int8_t *dst = L->wpack + (size_t)o * npk * 32;
                            const int8_t *src = L->wqT + (size_t)o * L->cin;
                            for (int p4 = 0; p4 < npk; p4++) {
                                int8_t *blk = dst + (size_t)p4 * 32;
                                for (int j = 0; j < 8; j++)
                                    for (int c = 0; c < 4; c++) {
                                        int ch = p4 * 4 + c;
                                        blk[j * 4 + c] =
                                            ch < L->cin ? src[ch] : 0;
                                    }
                            }
                        }
                    }
                }
            }
        }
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
        if (!L->wq || !L->wscale || !L->bq || !L->mult || !is || !os || !tk) {
            free(is);
            free(os);
            return -EINVAL;
        }
        L->in_scale = is[0];
        L->out_scale = os[0];
        free(is);
        free(os);
        {
            int kick = (int32_t)nic_rd_le32(tk->data);
            L->subpel = kick & 1;
            L->relu = (kick >> 1) & 1;
            /* bit 2 is the chain's residual flag; every layer carries it so
             * the chain records it wherever the writer happened to set it */
            ch->residual = (kick >> 2) & 1;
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
    /* g_s chains are optional: older integer blocks predate them and keep g_s
     * fully float.  Their presence switches that part of synthesis to int8;
     * has_gs records how far that goes (1 = sub-pixel, 2 = residual too). */
    if (nic_find(dir, "gss0.0.wq", NIC_DT_I8, 4, NULL)) {
        for (k = 0; k < 4; k++) {
            char gn[32];
            snprintf(gn, sizeof(gn), "gss%d", k);
            if ((ret = load_chain(dir, gn, 1, &net->gs_sub[k])))
                goto out;
        }
        net->has_gs = 1;
    }
    /* residual bodies are optional too; a block only loads when its first
     * tensor is present, so a file from before they were integerised still
     * decodes through the float residual blocks. */
    if (nic_find(dir, "gsr0_0.0.wq", NIC_DT_I8, 4, NULL)) {
        for (k = 0; k < 3; k++)
            for (int b = 0; b < NIC_INT_MAX_RES; b++) {
                char gn[32], probe[48];
                snprintf(gn, sizeof(gn), "gsr%d_%d", k, b);
                snprintf(probe, sizeof(probe), "%s.0.wq", gn);
                if (!nic_find(dir, probe, NIC_DT_I8, 4, NULL))
                    break;
                if ((ret = load_chain(dir, gn, 3, &net->gs_res[k][b])))
                    goto out;
            }
        if (net->has_gs)
            net->has_gs = 2;   /* sub-pixel and residual bodies both integer */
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
        free(ch->layer[i].wqT);
        free(ch->layer[i].wsum);
        free(ch->layer[i].wpack);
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
    for (int k = 0; k < 4; k++)
        free_chain(&net->gs_sub[k]);
    for (int k = 0; k < 3; k++)
        for (int b = 0; b < NIC_INT_MAX_RES; b++)
            free_chain(&net->gs_res[k][b]);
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

/* NHWC convolution on int8: planar input -> padded NHWC, dot product of 16
 * input channels at a time with madd_epi16 (s8 widened to s16, no saturation,
 * no bias trick), output planar int32.  Needs L->wqT laid out (kh*kw, cout,
 * cin) so each (ky,kx,out) channel block is contiguous.  Exact: the int32
 * accumulator is the same sum of products as conv_int_scalar. */
#if defined(__AVX2__)
static int32_t
nhwc_hsum(__m256i d)
{
    __m128i lo = _mm256_castsi256_si128(d), hi = _mm256_extracti128_si256(d, 1);
    __m128i s = _mm_add_epi32(lo, hi);
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4e));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xb1));
    return _mm_cvtsi128_si32(s);
}

/* one output channel's dot product over a kxk patch, cin int8 values.
 * w points at that channel's cin values for (ky,kx)=(0,0); successive kernel
 * positions are wstride apart because wqT is (k*k, cout, cin).
 *
 * The products are summed in the vector registers and reduced once at the
 * end: reducing after every 16-channel chunk costs four shuffle/add steps per
 * chunk and was the profile's hot spot.  The integer sum is the same either
 * way, so this does not change the result. */
static inline int32_t
nhwc_dot(const int8_t *base, const int8_t *w, int wp, int cin, int k, size_t wstride)
{
    __m256i vacc = _mm256_setzero_si256();
    int32_t tail = 0;
    int ky, kx, c;

    for (ky = 0; ky < k; ky++)
        for (kx = 0; kx < k; kx++) {
            const int8_t *ap = base + (size_t)ky * wp * cin + (size_t)kx * cin;
            const int8_t *wo = w + (size_t)(ky * k + kx) * wstride;
            for (c = 0; c + 16 <= cin; c += 16) {
                /* int8 -> int16 then madd: pairwise products are
                 * <= 127*127 = 16129 and sum <= 32258, no saturation */
                __m256i va = _mm256_cvtepi8_epi16(
                    _mm_loadu_si128((const __m128i *)(ap + c)));
                __m256i vw = _mm256_cvtepi8_epi16(
                    _mm_loadu_si128((const __m128i *)(wo + c)));
                vacc = _mm256_add_epi32(vacc, _mm256_madd_epi16(va, vw));
            }
            for (; c < cin; c++)
                tail += (int)ap[c] * (int)wo[c];
        }
    return nhwc_hsum(vacc) + tail;
}

/* 1x1 convolution as a GEMM with the pixel as the vector dimension.
 *
 * The per-pixel kernels above give one int32 per dpbusd chain, so a 1x1 layer
 * spends as many instructions reducing as multiplying.  Here the activation is
 * packed so that one 256-bit register holds eight pixels with four channels
 * each: every dpbusd lane ends up being one pixel's partial sum, and after
 * accumulating all channel blocks the eight lanes are eight finished outputs.
 * Two accumulators cover channels 0-3 and 4-7, added at the end, and the result
 * is stored straight into the planar output plane - no horizontal sum anywhere.
 *
 * Activation layout (cin rounded up to a multiple of 8, P rounded up to 8):
 *   ((cb * 2 + half) * (P/8) + pg) * 32 + lane * 4 + c
 * i.e. for each group of 8 channels, the low four channels of each 8-pixel
 * group, then the high four.  Stored unsigned as a + 128 like the NHWC kernel,
 * so the accumulator starts at bq - 128*wsum.
 *
 * Weights are broadcast on the fly with _mm256_set1_epi32, so this needs no
 * extra weight buffer and no change to the file format. */
#if defined(__AVXVNNI__)
/* True when the CPU has AVX-VNNI, so the dpbusd kernels can run.  The
 * __builtin_cpu_supports guard also covers running a binary built for a newer
 * CPU on an older one. */
static int
vnni_available(void)
{
    static int ok = -1;
    if (ok < 0)
        ok = __builtin_cpu_supports("avxvnni") ? 1 : 0;
    return ok;
}

#define GEMM_PG 8       /* pixels per register */

static int
conv_int_gemm_vnni(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
    int cin = L->cin, cout = L->cout, k = L->kh;
    size_t P = (size_t)H * W;
    int pg = (int)((P + GEMM_PG - 1) / GEMM_PG);       /* pixel groups */
    int npk = (cin + 3) / 4;                           /* four-channel groups */
    uint8_t *a = malloc((size_t)npk * 2 * (size_t)pg * 32);
    int vnni = 0;
#if defined(__AVXVNNI__)
    vnni = vnni_available();
#endif

    if (!k || k != 1)
        return -EINVAL;
    if (!a)
        return -ENOMEM;

    /* planar C x H x W -> packed groups of eight pixels.  Channels past cin
     * (and pixels past P) are the zero int8, stored as 128 unsigned, so they
     * contribute nothing once the 128 offset is cancelled. */
    for (int p4 = 0; p4 < npk; p4++)
        for (int half = 0; half < 2; half++)
            for (int g = 0; g < pg; g++) {
                uint8_t *d = a + (((size_t)p4 * 2 + (size_t)half) *
                                  (size_t)pg + (size_t)g) * 32;
                for (int lane = 0; lane < GEMM_PG; lane++) {
                    size_t p = (size_t)g * GEMM_PG + (size_t)lane;
                    for (int c = 0; c < 4; c++) {
                        int ch = p4 * 4 + half * 4 + c;
                        int v = (p < P && ch < cin) ? in[(size_t)ch * P + p] : 0;
                        d[(size_t)lane * 4 + (size_t)c] = (uint8_t)(v + 128);
                    }
                }
            }

    (void)vnni;
    for (int o = 0; o < cout; o++) {
        int32_t *op = acc + (size_t)o * P;
        const int8_t *wr = L->wqT + (size_t)o * cin;   /* (1, cout, cin) */
        const int8_t *wp = L->wpack + (size_t)o * npk * 32;
        int32_t bias = L->bq[o] - 128 * L->wsum[o];

#if defined(__AVXVNNI__)
        if (vnni) {
            for (int g = 0; g < pg; g++) {
                __m256i va = _mm256_set1_epi32(bias);
                __m256i vb = _mm256_setzero_si256();
                int p4;

                for (p4 = 0; p4 + 2 <= npk; p4 += 2) {
                    const uint8_t *lo = a + (((size_t)p4 * 2) *
                                             (size_t)pg + (size_t)g) * 32;
                    const uint8_t *hi = lo + (size_t)pg * 32;
                    va = _mm256_dpbusd_avx_epi32(
                        va, _mm256_loadu_si256((const __m256i *)lo),
                        _mm256_loadu_si256((const __m256i *)(wp + (size_t)p4 * 32)));
                    vb = _mm256_dpbusd_avx_epi32(
                        vb, _mm256_loadu_si256((const __m256i *)hi),
                        _mm256_loadu_si256((const __m256i *)(wp + (size_t)(p4 + 1) * 32)));
                }
                /* an odd number of four-channel groups leaves one behind */
                if (p4 < npk)
                    va = _mm256_dpbusd_avx_epi32(
                        va, _mm256_loadu_si256((const __m256i *)(a +
                            (((size_t)p4 * 2) * (size_t)pg + (size_t)g) * 32)),
                        _mm256_loadu_si256((const __m256i *)(wp + (size_t)p4 * 32)));
                va = _mm256_add_epi32(va, vb);
                /* Every channel is covered by a four-channel group now: the
                 * groups past cin hold 0 (+128), which the bias's
                 * -128*wsum already cancels, so there is no tail. */
                {
                    size_t p0 = (size_t)g * GEMM_PG;
                    size_t n = P - p0 < GEMM_PG ? P - p0 : GEMM_PG;
                    if (n == GEMM_PG)
                        _mm256_storeu_si256((__m256i *)(op + p0), va);
                    else {
                        int32_t tmp[GEMM_PG];
                        _mm256_storeu_si256((__m256i *)tmp, va);
                        for (size_t i = 0; i < n; i++)
                            op[p0 + i] = tmp[i];
                    }
                }
            }
            continue;
        }
#endif
        /* scalar fallback, same arithmetic */
        for (size_t p = 0; p < P; p++) {
            int32_t s = bias;
            for (int c = 0; c < cin; c++)
                s += (int)in[(size_t)c * P + p] * (int)wr[c];
            op[p] = s;
        }
        (void)a;
    }
    free(a);
    return 0;
}
#endif /* __AVXVNNI__ */

/* Output channels are processed in blocks so the accumulator planes being
 * written stay cache resident, and each NHWC activation patch is reused by
 * every output in the block instead of being re-read once per output. */
#define NHWC_OB 8

/* Scatter planar C x H x W into a zero-padded NHWC buffer, adding `bias` to
 * every stored byte.  With bias = 0 the padding is the int8 zero; with
 * bias = 128 the buffer holds unsigned activations (a + 128) and the padding
 * is 128, which is what the VNNI kernel needs.
 *
 * Blocked 16 channels x 16 rows x 16 columns: the naive pixel-major order
 * walks C planes with a stride of H*W bytes, so every channel is a separate
 * cache line miss.  Staying inside a small tile keeps those 16 runs in L1. */
#define XPOSE_TILE 16

static void
planar_to_nhwc(const int8_t *in, int cin, int H, int W, int p,
               uint8_t *nh, int wp, int bias)
{
    size_t plane = (size_t)H * W;

    memset(nh, (uint8_t)bias, (size_t)(H + 2 * p) * (size_t)wp * (size_t)cin);
    for (int c0 = 0; c0 < cin; c0 += XPOSE_TILE) {
        int cb = cin - c0 < XPOSE_TILE ? cin - c0 : XPOSE_TILE;
        for (int y0 = 0; y0 < H; y0 += XPOSE_TILE) {
            int yb = H - y0 < XPOSE_TILE ? H - y0 : XPOSE_TILE;
            for (int x0 = 0; x0 < W; x0 += XPOSE_TILE) {
                int xb = W - x0 < XPOSE_TILE ? W - x0 : XPOSE_TILE;
                for (int y = 0; y < yb; y++)
                    for (int x = 0; x < xb; x++) {
                        uint8_t *d = nh + ((size_t)(y0 + y + p) * (size_t)wp +
                                           (size_t)(x0 + x + p)) * (size_t)cin + c0;
                        const int8_t *s = in + (size_t)c0 * plane +
                                          (size_t)(y0 + y) * W + (x0 + x);
                        for (int c = 0; c < cb; c++)
                            d[c] = (uint8_t)(s[(size_t)c * plane] + bias);
                    }
            }
        }
    }
}

#if defined(__AVXVNNI__)
/* vpdpbusd: unsigned activation x signed weight, accumulated into int32 with
 * no intermediate 16-bit step, so there is nothing to saturate.  32 MACs per
 * instruction against the 16 of cvtepi8_epi16 + madd_epi16, and no sign
 * extension of the activation.  The activation is stored as a + 128, so the
 * caller starts the accumulator at bq - 128*wsum to cancel the offset. */
/* Same output-channel blocking as conv_int_nhwc, with the unsigned kernel.
 *
 * Two pixels share each weight load: the loop order is (pixel pair, kernel
 * position, 32-channel chunk) with four outputs x two pixels = eight int32
 * accumulators, exactly the eight YMM registers the dpbusd operands do not
 * need.  Every weight vector feeds two dpbusd, so the L1 load traffic per MAC
 * halves.
 *
 * The accumulators must be named variables, not an array indexed by the
 * runtime value ob: at -O2 gcc will not promote such an array to registers,
 * and the whole gain disappears (measured: 1.01x with the array, 1.16x end to
 * end and 1.55x on the big 128->512 layer with named accumulators).  The
 * library is built at -O2, so this is not a micro-benchmark artefact.
 *
 * An odd final column uses the single-pixel form, which is the same
 * arithmetic. */
#define VNNI_OB 4       /* outputs per pass, paired with two pixels */

static int
conv_int_nhwc_vnni(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
    int cin = L->cin, cout = L->cout, k = L->kh, p = k / 2;
    int hp = H + 2 * p, wp = W + 2 * p;
    size_t plane = (size_t)H * W;
    uint8_t *nh = malloc((size_t)hp * (size_t)wp * (size_t)cin);
    if (!nh)
        return -ENOMEM;
    planar_to_nhwc(in, cin, H, W, p, nh, wp, 128);

    for (int o0 = 0; o0 < cout; o0 += VNNI_OB) {
        int ob = cout - o0 < VNNI_OB ? cout - o0 : VNNI_OB;
        const int8_t *wb = L->wqT + (size_t)o0 * cin;
        size_t wstride = (size_t)cout * cin;

        /* bias, minus the 128 offset every stored byte contributes */
        for (int j = 0; j < ob; j++) {
            int32_t *op = acc + (size_t)(o0 + j) * plane;
            int32_t b = L->bq[o0 + j] - 128 * L->wsum[o0 + j];
            for (size_t i = 0; i < plane; i++)
                op[i] = b;
        }

        for (int y = 0; y < H; y++) {
            int x = 0;

            for (; x + 1 < W; x += 2) {
                const uint8_t *b0 = nh + ((size_t)y * (size_t)wp + (size_t)x) *
                                    (size_t)cin;
                const uint8_t *b1 = b0 + cin;
                /* Eight accumulators as named variables, not an array: at -O2
                 * the compiler will not promote vacc[] to registers when the
                 * trip count depends on `ob`, and the whole point of the two
                 * pixel form is that these stay in R8..R15.  VNNI_OB is 4 and
                 * the two pixels make eight. */
                __m256i a0r = _mm256_setzero_si256(), a1r = _mm256_setzero_si256();
                __m256i a2r = _mm256_setzero_si256(), a3r = _mm256_setzero_si256();
                __m256i a4r = _mm256_setzero_si256(), a5r = _mm256_setzero_si256();
                __m256i a6r = _mm256_setzero_si256(), a7r = _mm256_setzero_si256();
                int32_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0, t6 = 0, t7 = 0;
                int ky, kx, c;

                for (ky = 0; ky < k; ky++)
                    for (kx = 0; kx < k; kx++) {
                        const uint8_t *p0 = b0 + ((size_t)ky * (size_t)wp +
                                                  (size_t)kx) * (size_t)cin;
                        const uint8_t *p1 = b1 + ((size_t)ky * (size_t)wp +
                                                  (size_t)kx) * (size_t)cin;
                        size_t kpos = (size_t)(ky * k + kx) * wstride;
                        for (c = 0; c + 32 <= cin; c += 32) {
                            __m256i v0 = _mm256_loadu_si256(
                                (const __m256i *)(p0 + c));
                            __m256i v1 = _mm256_loadu_si256(
                                (const __m256i *)(p1 + c));
                            const int8_t *w0 = wb + kpos + c;
                            __m256i q0 = _mm256_loadu_si256((const __m256i *)(w0));
                            __m256i q1 = _mm256_loadu_si256((const __m256i *)(w0 + cin));
                            __m256i q2 = _mm256_loadu_si256((const __m256i *)(w0 + 2 * cin));
                            __m256i q3 = _mm256_loadu_si256((const __m256i *)(w0 + 3 * cin));
                            a0r = _mm256_dpbusd_avx_epi32(a0r, v0, q0);
                            a1r = _mm256_dpbusd_avx_epi32(a1r, v0, q1);
                            a2r = _mm256_dpbusd_avx_epi32(a2r, v0, q2);
                            a3r = _mm256_dpbusd_avx_epi32(a3r, v0, q3);
                            a4r = _mm256_dpbusd_avx_epi32(a4r, v1, q0);
                            a5r = _mm256_dpbusd_avx_epi32(a5r, v1, q1);
                            a6r = _mm256_dpbusd_avx_epi32(a6r, v1, q2);
                            a7r = _mm256_dpbusd_avx_epi32(a7r, v1, q3);
                        }
                        /* channel remainder (< 32): scalar for every output */
                        for (; c < cin; c++) {
                            const int8_t *w = wb + kpos + c;
                            int x0 = p0[c], x1 = p1[c];
                            t0 += x0 * w[0];
                            t1 += x0 * w[cin];
                            t2 += x0 * w[2 * cin];
                            t3 += x0 * w[3 * cin];
                            t4 += x1 * w[0];
                            t5 += x1 * w[cin];
                            t6 += x1 * w[2 * cin];
                            t7 += x1 * w[3 * cin];
                        }
                    }
                {
                    int32_t *op = acc + (size_t)o0 * plane + (size_t)y * W + x;
                    op[0] += nhwc_hsum(a0r) + t0;
                    op[1] += nhwc_hsum(a4r) + t4;
                    if (ob > 1) {
                        op[plane] += nhwc_hsum(a1r) + t1;
                        op[plane + 1] += nhwc_hsum(a5r) + t5;
                    }
                    if (ob > 2) {
                        op[2 * plane] += nhwc_hsum(a2r) + t2;
                        op[2 * plane + 1] += nhwc_hsum(a6r) + t6;
                    }
                    if (ob > 3) {
                        op[3 * plane] += nhwc_hsum(a3r) + t3;
                        op[3 * plane + 1] += nhwc_hsum(a7r) + t7;
                    }
                }
            }

            /* odd final column, single pixel */
            for (; x < W; x++) {
                const uint8_t *base = nh + ((size_t)y * (size_t)wp + (size_t)x) *
                                      (size_t)cin;
                __m256i vacc[VNNI_OB];
                int32_t tail[VNNI_OB] = {0};
                int j, ky, kx, c;

                for (j = 0; j < ob; j++)
                    vacc[j] = _mm256_setzero_si256();

                for (ky = 0; ky < k; ky++)
                    for (kx = 0; kx < k; kx++) {
                        const uint8_t *ap = base + ((size_t)ky * (size_t)wp +
                                                    (size_t)kx) * (size_t)cin;
                        size_t kpos = (size_t)(ky * k + kx) * wstride;
                        for (c = 0; c + 32 <= cin; c += 32) {
                            __m256i va = _mm256_loadu_si256(
                                (const __m256i *)(ap + c));
                            for (j = 0; j < ob; j++)
                                vacc[j] = _mm256_dpbusd_avx_epi32(
                                    vacc[j], va,
                                    _mm256_loadu_si256(
                                        (const __m256i *)(wb + kpos +
                                                          (size_t)j * cin + c)));
                        }
                        for (; c < cin; c++)
                            for (j = 0; j < ob; j++)
                                tail[j] += (int)ap[c] *
                                           (int)wb[kpos + (size_t)j * cin + c];
                    }
                for (j = 0; j < ob; j++)
                    acc[(size_t)(o0 + j) * plane + (size_t)y * W + x] +=
                        nhwc_hsum(vacc[j]) + tail[j];
            }
        }
    }
    free(nh);
    return 0;
}
#endif

static int
conv_int_nhwc(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
    int cin = L->cin, cout = L->cout, k = L->kh, p = k / 2;
    int hp = H + 2 * p, wp = W + 2 * p;
    size_t plane = (size_t)H * W;
    uint8_t *nh = malloc((size_t)hp * (size_t)wp * (size_t)cin);

    if (!nh)
        return -ENOMEM;
    planar_to_nhwc(in, cin, H, W, p, nh, wp, 0);

    for (int o0 = 0; o0 < cout; o0 += NHWC_OB) {
        int ob = cout - o0 < NHWC_OB ? cout - o0 : NHWC_OB;

        /* bias into this block's accumulator planes, same as the planar path */
        for (int j = 0; j < ob; j++) {
            int32_t *op = acc + (size_t)(o0 + j) * plane;
            int32_t b = L->bq[o0 + j];
            for (size_t i = 0; i < plane; i++)
                op[i] = b;
        }
        /* weights of this block: wqT is (k*k, cout, cin) */
        const int8_t *wb = L->wqT + (size_t)o0 * cin;
        size_t wstride = (size_t)cout * cin;

        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const int8_t *base = (const int8_t *)nh +
                                     ((size_t)y * (size_t)wp + (size_t)x) * (size_t)cin;
                int32_t *op = acc + (size_t)o0 * plane + (size_t)y * W + x;
                for (int j = 0; j < ob; j++)
                    op[(size_t)j * plane] +=
                        nhwc_dot(base, wb + (size_t)j * cin, wp, cin, k, wstride);
            }
    }
    free(nh);
    return 0;
}
#endif

static void
conv_int(const struct nic_int_layer *L, const int8_t *in, int H, int W, int32_t *acc)
{
#if defined(FFPIC_HAVE_VULKAN_NIC)
    /* The GPU path is only worth the upload for the large layers; the small
     * 32x48 ones are dominated by the dispatch itself.  NIC_NO_VULKAN turns
     * it off entirely so an A/B is one environment variable. */
    if (L->wqT && L->wsum && (size_t)H * W >= 4096 &&
        vk_nic_available() &&
        vk_nic_conv(in, L->cin, H, W, L->wqT, L->bq, L->wsum,
                    L->cout, L->kh, acc) == 0)
        return;
#endif
#if defined(__AVX2__)
    /* NIC_NO_SIMD forces the scalar path, for A/B correctness checks */
    static int scalar = -1;
    if (scalar < 0)
        scalar = getenv("NIC_NO_SIMD") != NULL;
    if (!scalar) {
        /* NHWC paths when the transposed weights are present (the g_s chains,
         * where the maps are large enough to pay off): VNNI first when the CPU
         * has it, else the 16-wide cvt+madd kernel; otherwise the planar
         * 8-wide path.  All three produce the same int32 accumulator. */
        if (L->wqT) {
#if defined(__AVXVNNI__)
            /* 1x1 layers have poor arithmetic intensity in the per-pixel
             * kernels (one reduction per two dpbusd); the GEMM form makes the
             * pixel the vector dimension instead. */
            if (L->kh == 1 && L->kw == 1 && L->wpack &&
                vnni_available() && conv_int_gemm_vnni(L, in, H, W, acc) == 0)
                return;
            if (vnni_available() && conv_int_nhwc_vnni(L, in, H, W, acc) == 0)
                return;
#endif
            if (conv_int_nhwc(L, in, H, W, acc) == 0)
                return;
        }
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
#if defined(FFPIC_HAVE_VULKAN_NIC)
    /* Keep a whole chain resident on the GPU: one upload, one readback, no
     * per-layer host round trip.  The small maps (the z-resolution chains) are
     * dispatch-bound, so they stay on the CPU - the same threshold conv_int
     * uses for a single layer.  NIC_NO_CHAIN forces the host path, for A/B
     * correctness checks. */
    static int no_chain = -1;
    if (no_chain < 0)
        no_chain = getenv("NIC_NO_CHAIN") != NULL;
    /* The threshold is on the chain's work, not its input: h_s starts at the
     * 12x8 z plane and upsamples twice, so its input is 96 pixels while every
     * convolution in it runs at 48x32 x 768.  Being an upsampling chain is
     * what earns it the GPU despite the small input - a chain that merely
     * keeps its (small) shape, like the group heads at 32x48, stays on the
     * CPU, where the dispatch is not amortised by the layer count. */
    size_t work = (size_t)H * W * (size_t)ch->layer[0].cin;
    int upsamples = 0;
    {
        int hh = H, ww = W;
        for (int i = 0; i < ch->nlayers; i++) {
            const struct nic_int_layer *L = &ch->layer[i];
            int och = L->subpel ? L->cout / 4 : L->cout;
            if (L->subpel)
                upsamples = 1;
            hh = L->subpel ? 2 * hh : hh;
            ww = L->subpel ? 2 * ww : ww;
            if ((size_t)hh * ww * (size_t)och > work)
                work = (size_t)hh * ww * (size_t)och;
        }
    }
    if (!no_chain && (H * W >= 4096 || upsamples) && work >= 4096 &&
        vk_nic_available() == 1) {
        float *o = NULL;
        int oh, ow;
        if (vk_nic_chain(ch, in, H, W, &o, &oh, &ow) == 0) {
            *outH = oh;
            *outW = ow;
            return o;
        }
    }
#endif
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
            if (i + 1 < ch->nlayers) {
                /* dequantise, ReLU and requantise against the next layer's
                 * input scale in one pass.  The arithmetic is exactly the
                 * three separate loops it replaces: dequantise is one multiply,
                 * ReLU one compare, quantise one divide and a round - all
                 * correctly rounded, so fusing them cannot change a value. */
                int8_t *q2 = malloc(nn);
                if (!q2) { free(q); return NULL; }
                float os = L->out_scale, ns = ch->layer[i + 1].in_scale;
                int relu = L->relu;
                for (size_t j = 0; j < nn; j++) {
                    float v = (float)q[j] * os;
                    if (relu && v < 0.0f)
                        v = 0.0f;
                    /* keep the divide: v * (1/ns) is not bit-identical to v / ns */
                    float r = rintf(v / ns);
                    q2[j] = (int8_t)(r < -127.0f ? -127.0f : (r > 127.0f ? 127.0f : r));
                }
                cur = q2;
            } else {
                /* last layer: the float output is what the caller wants */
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
                out = fl;
            }
        }
        free(q);
    }
    /* residual chain: output = dequantised conv + the float input (same shape,
     * because the body preserves channels and resolution) */
    if (ch->residual && out) {
        size_t nn = (size_t)c * (size_t)h * w;
        for (size_t j = 0; j < nn; j++)
            out[j] += in[j];
    }
    *outH = h; *outW = w;
    return out;
}
